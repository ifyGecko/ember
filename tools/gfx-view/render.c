/*
 * render.c - Drawing the calls of a stream with OpenGL 4.5.
 *
 * What is kept, by where it lies in the stream's memory: surfaces drawn to, decoded textures,
 * decoded vertex streams, index buffers. A surface's pixels are in two places, and three states say
 * which is right:
 *
 *   stale     memory is newer: loaded from there before the next use
 *   ahead     the GPU is newer: written to memory before anything reads those bytes there (`flush`)
 *   neither   both hold the same
 *
 * A call that draws to a surface makes it ahead, and all else that lies on its bytes stale. The run
 * writing into one that is ahead (gv_render_memory) first brings its pixels to memory, around the
 * new bytes, and then makes it stale. So memory is right whenever something is read from it, and
 * pixels move only when something else than the surface itself, or a texture that is the same image,
 * looks at them.
 *
 * Rows go from the top: row 0 of a surface is row 0 of its texture, and GL's window y is the row, so
 * nothing is turned over. The clip volume's y is as the library has it.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "gl.h"
#include "glsl.h"
#include "image.h"
#include "render.h"

typedef struct range { uint64_t first, last; } range;       /* both in it */

static range range_of(uint64_t addr, uint64_t n) { return (range){ addr, addr + (n - 1) }; }
static bool meet(range a, range b) { return a.first <= b.last && b.first <= a.last; }

typedef struct surf {
    struct surf    *next;
    uam_gfx_surface key;
    range           at;
    gv_kind         kind;
    GLuint          tex, fbo;
    bool            stale, ahead, target;       /* target: of the call in progress */
    uint64_t        used, bytes;
} surf;

typedef struct image {
    struct image   *next;
    uam_gfx_texture key;            /* what of it says how to sample is zero */
    range           at;
    GLuint          tex;            /* 0: too large, or the driver has no room */
    bool            stale;
    uint64_t        used, bytes;
} image;

/* A stream's elements from `first` on as vectors, or the draw's triangles as a list of vertices. */
typedef struct buffer {
    struct buffer  *next;
    uam_gfx_stream  stream;         /* a stream; type 0: indices */
    uam_gfx_indices index;
    uint32_t        first, n;       /* elements; vertices of the draw */
    uint8_t         prim, provoking;
    range           at;
    bool            always;         /* its bytes are no one range: stale whenever memory changes */
    GLuint          buf;
    bool            stale;
    uint32_t        lo, count;      /* indices: the least vertex number, and how many from it on */
    uint32_t       *numbers;        /* far apart: each corner's number, and buf counts corners */
    uint64_t        used, bytes;
} buffer;

typedef struct program_key {
    const uam_gfx_program *vp, *fp;
    gv_variant             v;
} program_key;
typedef struct linked {
    struct linked *next;
    uint32_t       hash;
    program_key    key;
    GLuint         gl;              /* 0: the driver refused it */
    uint64_t       used;
} linked;
#define MAX_LINKED 2048u

typedef struct sampler {
    struct sampler *next;
    uint8_t         wrap_s, wrap_t, mag, min, mip;
    float           border[4];
    GLuint          gl;
} sampler;
#define MAX_SAMPLERS 256u

struct gv_render {
    uam_gfx_mem  mem;
    gv_limits    limits;
    gv_stats     stats;
    void       (*say)(const char *line);
    unsigned     said;
    uam_gfx     *reader;            /* the library, for reading a depth surface back as a picture */
    surf        *surfs;
    image       *images;
    buffer      *buffers;
    linked      *programs;
    sampler     *samplers;
    unsigned     nprograms, nsamplers;
    uint64_t     bytes, clock;      /* kept on the GPU; counts calls */
    GLuint       vao, fbo, stream_buf[UAM_GFX_MAX_INPUTS + 1], consts[2], block, show, show_tex;
    GLuint       temps[UAM_GFX_MAX_UNITS];      /* textures of this draw alone */
    unsigned     ntemps;
    float        const_now[2][UAM_GFX_MAX_CONSTS * 4];
    bool         const_there[2];
    gv_draw_block block_now;
    GLint        max_viewport[2], max_texture;
};

enum { SAY_SHADER = 1, SAY_SIZE = 2, SAY_SLOW = 4, SAY_FRAMEBUFFER = 8, SAY_ERROR = 16, SAY_LOST = 32,
       SAY_MEMORY = 64 };

static void say(gv_render *r, unsigned kind, const char *line)
{
    if (!(r->said & kind) && r->say)
        r->say(line);
    r->said |= kind;
}

#define UPLOAD_UNIT (GL_TEXTURE0 + UAM_GFX_MAX_UNITS)       /* no draw samples it */

static const struct { GLenum internal, format, type; } gl_kind[GV_KINDS] = {
    [GV_UNORM8] = { GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE },
    [GV_UNORM16] = { GL_RGBA16, GL_RGBA, GL_UNSIGNED_SHORT },
    [GV_HALF] = { GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT },
    [GV_FLOAT] = { GL_RGBA32F, GL_RGBA, GL_FLOAT },
    [GV_565] = { GL_RGB565, GL_RGB, GL_UNSIGNED_SHORT_5_6_5 },
    [GV_5551] = { GL_RGB5_A1, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1 },
    [GV_4444] = { GL_RGBA4, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4 },
    [GV_DEPTH16] = { GL_DEPTH_COMPONENT16, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT },
    [GV_DEPTH24S8] = { GL_DEPTH24_STENCIL8, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8 },
};

static bool gl_failed(gv_render *r)
{
    bool any = false;
    for (unsigned i = 0; i < 16 && gl.GetError() != GL_NO_ERROR; i++)
        any = true;
    if (any)
        say(r, SAY_ERROR, "the driver reported an error (out of memory?); some of the picture may be missing");
    return any;
}

/* ---- surfaces ----------------------------------------------------------------------------------------- */

static unsigned row_bytes(const surf *s) { return s->key.w * (unsigned)uam_gfx_format_size(s->key.format); }

/* Whether bytes of `at` may be pixels of s: not those between its rows. */
static bool touches(const surf *s, range at)
{
    if (!meet(s->at, at))
        return false;
    if (s->key.layout != UAM_GFX_LINEAR || at.first < s->at.first || at.last - at.first >= s->key.pitch)
        return true;
    const uint64_t from = (at.first - s->at.first) % s->key.pitch;
    return from < row_bytes(s) || from + (at.last - at.first) >= s->key.pitch;
}

/* Whether two surfaces share bytes. Two side by side in rows of one pitch do not. */
static bool share(const surf *a, const surf *b)
{
    if (!meet(a->at, b->at))
        return false;
    if (a->key.layout != UAM_GFX_LINEAR || b->key.layout != UAM_GFX_LINEAR || a->key.pitch != b->key.pitch)
        return true;
    const surf *x = a->at.first <= b->at.first ? a : b, *y = x == a ? b : a;
    const uint64_t from = (y->at.first - x->at.first) % x->key.pitch;
    return from < row_bytes(x) || from + row_bytes(y) > x->key.pitch;
}

static void use_fbo(gv_render *r, surf *s)
{
    if (!s->fbo) {
        const bool depth = s->kind == GV_DEPTH16 || s->kind == GV_DEPTH24S8;
        gl.GenFramebuffers(1, &s->fbo);
        gl.BindFramebuffer(GL_FRAMEBUFFER, s->fbo);
        gl.FramebufferTexture2D(GL_FRAMEBUFFER, s->kind == GV_DEPTH16 ? GL_DEPTH_ATTACHMENT
                                : depth ? GL_DEPTH_STENCIL_ATTACHMENT : GL_COLOR_ATTACHMENT0,
                                GL_TEXTURE_2D, s->tex, 0);
        const GLenum to = depth ? GL_NONE : GL_COLOR_ATTACHMENT0;
        gl.DrawBuffers(1, &to);
        gl.ReadBuffer(to);
        if (gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            say(r, SAY_FRAMEBUFFER, "the driver cannot draw to a surface of the stream");
    }
    gl.BindFramebuffer(GL_FRAMEBUFFER, s->fbo);
}

/* The pixels into the stream's memory. */
static void store(gv_render *r, surf *s)
{
    void *px = malloc((size_t)s->key.w * s->key.h * gv_kind_size(s->kind));
    s->ahead = false;
    if (!px) {
        say(r, SAY_MEMORY, "out of memory: a surface could not be read back");
        return;
    }
    use_fbo(r, s);
    gl.ReadPixels(0, 0, s->key.w, s->key.h, gl_kind[s->kind].format, gl_kind[s->kind].type, px);
    if (!gv_surface_store(&r->mem, &s->key, px))
        say(r, SAY_MEMORY, "out of memory: a surface could not be read back");
    free(px);
    r->stats.readbacks++;
}

/* Someone is about to read these bytes of memory. */
static void flush(gv_render *r, range at)
{
    for (surf *s = r->surfs; s; s = s->next)
        if (s->ahead && touches(s, at))
            store(r, s);
}

static bool same_surface(const uam_gfx_surface *a, const uam_gfx_surface *b)
{
    return a->addr == b->addr && a->w == b->w && a->h == b->h && a->format == b->format &&
           a->layout == b->layout && a->endian == b->endian &&
           (a->layout != UAM_GFX_LINEAR || a->pitch == b->pitch || a->h == 1);
}

static void load(gv_render *r, surf *s)
{
    void *px = malloc((size_t)s->key.w * s->key.h * gv_kind_size(s->kind));
    if (px && gv_surface_load(&r->mem, &s->key, px)) {
        gl.ActiveTexture(UPLOAD_UNIT);
        gl.BindTexture(GL_TEXTURE_2D, s->tex);
        gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, s->key.w, s->key.h, gl_kind[s->kind].format,
                         gl_kind[s->kind].type, px);
    } else {
        say(r, SAY_MEMORY, "out of memory: a surface could not be loaded");
    }
    free(px);
    s->stale = false;
    r->stats.uploads++;
}

/* The surface on the GPU, its pixels right, or about to be written all (`covered`). NULL: it is too
 * large. */
static surf *surface(gv_render *r, const uam_gfx_surface *key, bool covered)
{
    surf *s = r->surfs;
    while (s && !same_surface(&s->key, key))
        s = s->next;
    if (!s) {
        const gv_kind kind = gv_surface_kind(key);
        const uint64_t bytes = (uint64_t)key->w * key->h * gv_kind_size(kind);
        if (bytes > r->limits.gpu_bytes || key->w > r->max_texture || key->h > r->max_texture) {
            say(r, SAY_SIZE, "a surface or texture above --max-gpu is left out");
            return NULL;
        }
        s = calloc(1, sizeof *s);
        if (!s)
            return NULL;
        s->key = *key;
        s->kind = kind;
        s->bytes = bytes;
        s->at = range_of(key->addr, gv_surface_bytes(key));
        s->stale = true;
        gl_failed(r);
        gl.ActiveTexture(UPLOAD_UNIT);
        gl.GenTextures(1, &s->tex);
        gl.BindTexture(GL_TEXTURE_2D, s->tex);
        gl.TexStorage2D(GL_TEXTURE_2D, 1, gl_kind[kind].internal, key->w, key->h);
        if (gl_failed(r)) {
            gl.DeleteTextures(1, &s->tex);
            free(s);
            return NULL;
        }
        r->bytes += bytes;
        s->next = r->surfs;
        r->surfs = s;
    }
    s->used = r->clock;
    for (surf *o = r->surfs; o; o = o->next)        /* those that lie on it */
        if (o != s && o->ahead && !o->target && share(o, s))
            store(r, o);
    if (s->stale && !covered)
        load(r, s);
    s->stale = false;
    return s;
}

/* The call drew to s: what else lies there is old. */
static void drawn(gv_render *r, surf *s)
{
    s->ahead = true;
    for (surf *o = r->surfs; o; o = o->next)
        if (o != s && !o->target && share(o, s))
            o->stale = true;
    for (image *i = r->images; i; i = i->next)
        i->stale |= touches(s, i->at);
    for (buffer *b = r->buffers; b; b = b->next)
        b->stale |= b->always || touches(s, b->at);
}

void gv_render_memory(gv_render *r, uint64_t addr, uint64_t n)
{
    const range at = range_of(addr, n);
    for (surf *s = r->surfs; s; s = s->next) {
        if (!touches(s, at))
            continue;
        if (s->ahead) {             /* the new bytes stay, the pixels around them are the GPU's */
            uint8_t *bytes = malloc(n);
            const bool there = bytes && r->mem.read(r->mem.ctx, addr, bytes, n);
            store(r, s);
            if (there)
                r->mem.write(r->mem.ctx, addr, bytes, n);
            free(bytes);
        }
        s->stale = true;
    }
    for (image *i = r->images; i; i = i->next)
        i->stale |= meet(i->at, at);
    for (buffer *b = r->buffers; b; b = b->next)
        b->stale |= b->always || meet(b->at, at);
}

void gv_render_store(gv_render *r, const uam_gfx_surface *key)
{
    flush(r, range_of(key->addr, gv_surface_bytes(key)));
}

/* ---- textures -------------------------------------------------------------------------------------------- */

/* What of a texture says which texels there are; the rest is zero. */
static uam_gfx_texture texels_of(const uam_gfx_texture *t)
{
    uam_gfx_texture k;
    memset(&k, 0, sizeof k);
    k.addr = t->addr;
    k.pitch = t->layout == UAM_GFX_LINEAR ? t->pitch : 0;
    k.face_pitch = t->shape == UAM_GFX_TEX_CUBE ? t->face_pitch : 0;
    k.w = t->w;
    k.h = t->h;
    k.format = t->format;
    k.layout = t->layout;
    k.endian = t->endian;
    k.shape = t->shape;
    k.levels = (uint8_t)(t->mip == UAM_GFX_MIP_NONE ? 1 : gv_texture_levels(t));
    return k;
}

static void load_image(gv_render *r, image *i)
{
    const uam_gfx_texture *t = &i->key;
    const gv_kind kind = gv_texture_kind(t->format);
    const bool cube = t->shape == UAM_GFX_TEX_CUBE;
    const GLenum target = cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
    void *px = malloc((size_t)t->w * t->h * gv_kind_size(kind));
    uint8_t *raw = malloc(gv_texture_room(t));
    flush(r, i->at);
    gl.ActiveTexture(UPLOAD_UNIT);
    gl.BindTexture(target, i->tex);
    if (px && raw)
        for (unsigned face = 0; face < (cube ? 6u : 1u); face++)
            for (unsigned level = 0; level < t->levels; level++) {
                gv_texture_load(&r->mem, t, face, level, px, raw);
                gl.TexSubImage2D(cube ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : GL_TEXTURE_2D,
                                 (GLint)level, 0, 0, (GLsizei)gv_level_side(t->w, level),
                                 (GLsizei)gv_level_side(t->h, level), gl_kind[kind].format,
                                 gl_kind[kind].type, px);
            }
    else
        say(r, SAY_MEMORY, "out of memory: a texture could not be loaded");
    free(px);
    free(raw);
    i->stale = false;
    r->stats.uploads++;
}

static image *new_image(gv_render *r, const uam_gfx_texture *key)
{
    const gv_kind kind = gv_texture_kind(key->format);
    const bool cube = key->shape == UAM_GFX_TEX_CUBE;
    const GLenum target = cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
    image *i = calloc(1, sizeof *i);
    if (!i)
        return NULL;
    memcpy(&i->key, key, sizeof *key);         /* with what lies between its members */
    i->at = range_of(key->addr, gv_texture_bytes(key, key->levels));
    i->stale = true;
    uint64_t bytes = 0;
    for (unsigned l = 0; l < key->levels; l++)
        bytes += (uint64_t)gv_level_side(key->w, l) * gv_level_side(key->h, l) * gv_kind_size(kind);
    bytes *= cube ? 6 : 1;
    if (bytes > r->limits.gpu_bytes || key->w > r->max_texture || key->h > r->max_texture) {
        say(r, SAY_SIZE, "a surface or texture above --max-gpu is left out");
    } else {
        gl_failed(r);
        gl.ActiveTexture(UPLOAD_UNIT);
        gl.GenTextures(1, &i->tex);
        gl.BindTexture(target, i->tex);
        gl.TexStorage2D(target, key->levels, gl_kind[kind].internal, key->w, key->h);
        if (gl_failed(r)) {
            gl.DeleteTextures(1, &i->tex);
            i->tex = 0;
        } else {
            i->bytes = bytes;
            r->bytes += bytes;
        }
    }
    i->next = r->images;
    r->images = i;
    return i;
}

/* A surface that is ahead and is this image, texel for texel; NULL: none. */
static surf *drawn_image(gv_render *r, const uam_gfx_texture *key)
{
    if (key->levels != 1 || key->shape == UAM_GFX_TEX_CUBE)
        return NULL;
    const uam_gfx_surface want = { .addr = key->addr, .pitch = key->pitch, .w = key->w, .h = key->h,
                                   .format = key->format, .layout = key->layout, .endian = key->endian };
    for (surf *s = r->surfs; s; s = s->next)
        if (s->ahead && same_surface(&s->key, &want))
            return s;
    return NULL;
}

static GLuint sampler_of(gv_render *r, const uam_gfx_texture *t)
{
    static const GLint wraps[] = { GL_REPEAT, GL_MIRRORED_REPEAT, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_BORDER };
    static const GLint mins[3][2] = { { GL_NEAREST, GL_LINEAR },
        { GL_NEAREST_MIPMAP_NEAREST, GL_LINEAR_MIPMAP_NEAREST },
        { GL_NEAREST_MIPMAP_LINEAR, GL_LINEAR_MIPMAP_LINEAR } };
    sampler want;
    memset(&want, 0, sizeof want);
    const bool cube = t->shape == UAM_GFX_TEX_CUBE;
    want.wrap_s = cube ? (uint8_t)UAM_GFX_WRAP_CLAMP : t->wrap_s;
    want.wrap_t = cube || t->shape == UAM_GFX_TEX_1D ? (uint8_t)UAM_GFX_WRAP_CLAMP : t->wrap_t;
    want.mag = t->mag;
    want.min = t->min;
    want.mip = t->mip;
    if (want.wrap_s == UAM_GFX_WRAP_BORDER || want.wrap_t == UAM_GFX_WRAP_BORDER)
        gv_texture_border(t, want.border);
    for (sampler *s = r->samplers; s; s = s->next)
        if (s->wrap_s == want.wrap_s && s->wrap_t == want.wrap_t && s->mag == want.mag &&
            s->min == want.min && s->mip == want.mip && !memcmp(s->border, want.border, sizeof s->border))
            return s->gl;
    if (r->nsamplers >= MAX_SAMPLERS) {
        /* the oldest goes; those of this draw are among the newest */
        sampler **p = &r->samplers;
        while ((*p)->next)
            p = &(*p)->next;
        gl.DeleteSamplers(1, &(*p)->gl);
        free(*p);
        *p = NULL;
        r->nsamplers--;
    }
    sampler *s = malloc(sizeof *s);
    if (!s)
        return 0;
    *s = want;
    gl.GenSamplers(1, &s->gl);
    gl.SamplerParameteri(s->gl, GL_TEXTURE_WRAP_S, wraps[s->wrap_s]);
    gl.SamplerParameteri(s->gl, GL_TEXTURE_WRAP_T, wraps[s->wrap_t]);
    gl.SamplerParameteri(s->gl, GL_TEXTURE_MAG_FILTER, s->mag ? GL_LINEAR : GL_NEAREST);
    gl.SamplerParameteri(s->gl, GL_TEXTURE_MIN_FILTER, mins[s->mip][s->min]);
    gl.SamplerParameterfv(s->gl, GL_TEXTURE_BORDER_COLOR, s->border);
    s->next = r->samplers;
    r->samplers = s;
    r->nsamplers++;
    return s->gl;
}

/* Bind the texture of unit u. */
static void bind_texture(gv_render *r, unsigned u, const uam_gfx_texture *t)
{
    const uam_gfx_texture key = texels_of(t);
    const GLenum target = t->shape == UAM_GFX_TEX_CUBE ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
    const surf *s = drawn_image(r, &key);
    GLuint tex = s ? s->tex : 0;
    if (s && s->target) {           /* a texture the draw writes to: as it was before */
        GLuint copy;
        gl.ActiveTexture(UPLOAD_UNIT);
        gl.GenTextures(1, &copy);
        gl.BindTexture(GL_TEXTURE_2D, copy);
        gl.TexStorage2D(GL_TEXTURE_2D, 1, gl_kind[s->kind].internal, s->key.w, s->key.h);
        gl.CopyImageSubData(s->tex, GL_TEXTURE_2D, 0, 0, 0, 0, copy, GL_TEXTURE_2D, 0, 0, 0, 0,
                            s->key.w, s->key.h, 1);
        r->temps[r->ntemps++] = tex = copy;
    }
    if (!s) {
        image *i = r->images;
        while (i && memcmp(&i->key, &key, sizeof key))
            i = i->next;
        i = i ? i : new_image(r, &key);
        if (i) {
            i->used = r->clock;
            if (i->tex && i->stale)
                load_image(r, i);
            tex = i->tex;
        }
    }
    gl.ActiveTexture(GL_TEXTURE0 + u);
    gl.BindTexture(target, tex);
    gl.BindSampler(u, sampler_of(r, t));
}

/* ---- vertices -------------------------------------------------------------------------------------------------- */

/* Elements first, first + 1, ... (or first + each of numbers), modulo 2^32, as vectors. */
static void load_elements(gv_render *r, const uam_gfx_stream *t, uint32_t first, uint32_t n,
                          const uint32_t *numbers, float (*out)[4])
{
    const size_t size = gv_element_bytes(t);
    const uint64_t span = (uint64_t)(n - 1) * t->stride + size;
    const uint64_t at = t->addr + (uint64_t)first * t->stride;
    if (!numbers && first <= UINT32_MAX - (n - 1) && at >= t->addr && at <= UINT64_MAX - span &&
        span <= 65536 + 64 * (uint64_t)n) {
        uint8_t *bytes = malloc(span);
        flush(r, range_of(at, span));
        if (bytes && r->mem.read(r->mem.ctx, at, bytes, span)) {
            for (uint32_t i = 0; i < n; i++)
                gv_element(t, bytes + (size_t)i * t->stride, out[i]);
            free(bytes);
            return;
        }
        free(bytes);
    }
    for (uint32_t i = 0; i < n; i++) {
        uint8_t b[16];
        const uint32_t e = first + (numbers ? numbers[i] : i);
        const uint64_t a = t->addr + (uint64_t)e * t->stride;
        if (a <= UINT64_MAX - size)
            flush(r, range_of(a, size));
        if (!r->mem.read(r->mem.ctx, a, b, size))
            memset(b, 0, size);
        gv_element(t, b, out[i]);
    }
}

static void put_buffer(GLenum target, GLuint buf, const void *bytes, size_t n, GLenum how)
{
    gl.BindBuffer(target, buf);
    gl.BufferData(target, (GLsizeiptr)n, bytes, how);
}

static buffer *new_buffer(gv_render *r)
{
    buffer *b = calloc(1, sizeof *b);
    if (!b)
        return NULL;
    gl.GenBuffers(1, &b->buf);
    b->stale = true;
    b->next = r->buffers;
    r->buffers = b;
    return b;
}
static void sized(gv_render *r, buffer *b, uint64_t bytes)
{
    r->bytes += bytes - b->bytes;
    b->bytes = bytes;
}

/* The draw's triangles as numbers of vertices: its corners in order, each strip's and fan's
 * triangle written out, so that the corner that gives the flat attributes is where GL looks. NULL:
 * out of memory. `corners` belong to whole triangles. */
static buffer *triangles(gv_render *r, const uam_gfx_state *s, const uam_gfx_draw_info *d,
                         uint32_t corners)
{
    buffer *b = r->buffers;
    while (b && !(!b->stream.type && b->index.type == d->index.type && b->n == corners &&
                  b->prim == d->prim && b->provoking == s->provoking &&
                  (!d->index.type || (b->index.addr == d->index.addr && b->index.endian == d->index.endian))))
        b = b->next;
    const size_t size = d->index.type == UAM_GFX_INDEX_U16 ? 2 : 4;
    if (!b) {
        if (!(b = new_buffer(r)))
            return NULL;
        b->index = d->index;
        b->n = corners;
        b->prim = d->prim;
        b->provoking = s->provoking;
        const uint64_t bytes = corners * (uint64_t)size;
        b->always = d->index.type && d->index.addr > UINT64_MAX - bytes;
        b->at = d->index.type && !b->always ? range_of(d->index.addr, bytes) : (range){ 1, 0 };
    }
    b->used = r->clock;
    if (!b->stale)
        return b;
    uint32_t *v = malloc(corners * sizeof *v);
    const uint32_t ntri = d->prim == UAM_GFX_TRIANGLES ? corners / 3 : corners - 2;
    uint32_t *list = malloc(ntri * 3 * sizeof *list);
    uint8_t *raw = d->index.type ? malloc(corners * size) : NULL;
    if (!v || !list || (d->index.type && !raw)) {
        free(v);
        free(list);
        free(raw);
        return NULL;
    }
    if (raw) {
        if (!b->always)
            flush(r, b->at);
        if (b->always || !r->mem.read(r->mem.ctx, d->index.addr, raw, corners * size))
            for (uint32_t i = 0; i < corners; i++)
                if (!r->mem.read(r->mem.ctx, d->index.addr + i * (uint64_t)size, raw + i * size, size))
                    memset(raw + i * size, 0, size);
    }
    uint32_t lo = UINT32_MAX, hi = 0;
    for (uint32_t i = 0; i < corners; i++) {
        v[i] = raw ? gv_word(raw + i * size, (unsigned)size, d->index.endian) : i;
        lo = v[i] < lo ? v[i] : lo;
        hi = v[i] > hi ? v[i] : hi;
    }
    free(raw);
    /* numbers far apart: each corner is a vertex of its own */
    const bool far = hi - lo >= 4096 && hi - lo > 2 * (uint64_t)corners;
    free(b->numbers);
    b->numbers = NULL;
    b->lo = far ? 0 : lo;
    b->count = far ? corners : hi - lo + 1;
    const bool first = s->provoking == UAM_GFX_PROVOKING_FIRST;
    for (uint32_t i = 0; i < ntri; i++) {
        uint32_t t[3] = { i, i + 1, i + 2 };
        if (d->prim == UAM_GFX_TRIANGLES)
            t[0] = 3 * i, t[1] = 3 * i + 1, t[2] = 3 * i + 2;
        else if (d->prim == UAM_GFX_TRIANGLE_STRIP && (i & 1) && first)
            t[1] = i + 2, t[2] = i + 1;
        else if (d->prim == UAM_GFX_TRIANGLE_STRIP && (i & 1))
            t[0] = i + 1, t[1] = i;
        else if (d->prim == UAM_GFX_TRIANGLE_FAN && first)
            t[0] = i + 1, t[1] = i + 2, t[2] = 0;
        else if (d->prim == UAM_GFX_TRIANGLE_FAN)
            t[0] = 0;
        for (unsigned c = 0; c < 3; c++)
            list[3 * (size_t)i + c] = far ? t[c] : v[t[c]] - lo;
    }
    put_buffer(GL_ELEMENT_ARRAY_BUFFER, b->buf, list, ntri * 3 * sizeof *list, GL_STATIC_DRAW);
    sized(r, b, ntri * 3 * (uint64_t)sizeof *list);
    if (far)
        b->numbers = v;
    else
        free(v);
    free(list);
    b->stale = false;
    return b;
}

/* The elements first to first + n - 1 of a stream, kept. NULL: out of memory. */
static buffer *elements(gv_render *r, const uam_gfx_stream *t, uint32_t first, uint32_t n)
{
    buffer *b = r->buffers;
    while (b && !(b->stream.type == t->type && b->stream.addr == t->addr && b->stream.stride == t->stride &&
                  b->stream.ncomp == t->ncomp && b->stream.endian == t->endian && b->first == first &&
                  b->n == n))
        b = b->next;
    if (!b) {
        if (!(b = new_buffer(r)))
            return NULL;
        b->stream = *t;
        b->first = first;
        b->n = n;
        const uint64_t span = (uint64_t)(n - 1) * t->stride + gv_element_bytes(t);
        const uint64_t at = t->addr + (uint64_t)first * t->stride;
        b->always = first > UINT32_MAX - (n - 1) || at < t->addr || at > UINT64_MAX - span;
        b->at = b->always ? (range){ 1, 0 } : range_of(at, span);
    }
    b->used = r->clock;
    if (!b->stale)
        return b;
    float (*v)[4] = malloc(n * sizeof *v);
    if (!v)
        return NULL;
    load_elements(r, t, first, n, NULL, v);
    put_buffer(GL_ARRAY_BUFFER, b->buf, v, n * sizeof *v, GL_STATIC_DRAW);
    sized(r, b, n * (uint64_t)sizeof *v);
    free(v);
    b->stale = false;
    return b;
}

/* The inputs in `uses` as vertex attributes. b: the draw's triangles; vertex j of the arrays is
 * number b->lo + j, or b->numbers[j]. */
static bool bind_vertices(gv_render *r, const uam_gfx_state *s, const uam_gfx_draw_info *d,
                          uint32_t uses, const buffer *b)
{
    bool own = false;
    for (unsigned i = 0; i < UAM_GFX_MAX_INPUTS; i++) {
        const uam_gfx_stream *t = &s->stream[i];
        float one[4] = { 0, 0, 0, 1 };
        if (!(uses >> i & 1)) {
            gl.DisableVertexAttribArray(i);
            continue;
        }
        if (t->type && (t->divisor || !t->stride)) {
            const uint32_t none = 0;
            load_elements(r, t, t->divisor ? d->instance / t->divisor : 0, 1, &none, &one);
        } else if (t->type && b->numbers) {
            float (*v)[4] = malloc(b->count * sizeof *v);
            if (!v)
                return false;
            load_elements(r, t, d->first, b->count, b->numbers, v);
            put_buffer(GL_ARRAY_BUFFER, r->stream_buf[i], v, b->count * sizeof *v, GL_STREAM_DRAW);
            free(v);
            gl.VertexAttribPointer(i, 4, GL_FLOAT, GL_FALSE, 0, NULL);
            gl.EnableVertexAttribArray(i);
            continue;
        } else if (t->type) {
            const buffer *e = elements(r, t, d->first + b->lo, b->count);
            if (!e)
                return false;
            gl.BindBuffer(GL_ARRAY_BUFFER, e->buf);
            gl.VertexAttribPointer(i, 4, GL_FLOAT, GL_FALSE, 0, NULL);
            gl.EnableVertexAttribArray(i);
            continue;
        } else if (i < d->ninputs) {
            const size_t stride = d->ninputs * 16u;
            gl.BindBuffer(GL_ARRAY_BUFFER, r->stream_buf[UAM_GFX_MAX_INPUTS]);
            if (!own)
                gl.BufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(b->count * stride), d->inputs, GL_STREAM_DRAW);
            own = true;
            gl.VertexAttribPointer(i, 4, GL_FLOAT, GL_FALSE, (GLsizei)stride, (const void *)(uintptr_t)(i * 16u));
            gl.EnableVertexAttribArray(i);
            continue;
        } else if (d->fixed) {
            memcpy(one, d->fixed + i * 4u, sizeof one);
        }
        gl.DisableVertexAttribArray(i);
        gl.VertexAttrib4fv(i, one);
    }
    return true;
}

/* ---- shaders ------------------------------------------------------------------------------------------------------ */

static uint32_t hash_of(const void *bytes, size_t n)
{
    const uint8_t *p = bytes;
    uint32_t h = 0x811C9DC5u;
    while (n--)
        h = (h ^ *p++) * 0x01000193u;
    return h;
}

static GLuint compile(gv_render *r, GLenum stage, char *text)
{
    GLint ok = 0;
    if (!text)
        return 0;
    const GLuint s = gl.CreateShader(stage);
    gl.ShaderSource(s, 1, (const GLchar *const *)&text, NULL);
    gl.CompileShader(s);
    gl.GetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[600] = "", line[700];
        gl.GetShaderInfoLog(s, sizeof log, NULL, log);
        snprintf(line, sizeof line, "the driver refused a shader; its draws are left out: %s", log);
        say(r, SAY_SHADER, line);
    }
    free(text);
    if (ok)
        return s;
    gl.DeleteShader(s);
    return 0;
}

static void drop_linked(gv_render *r, linked **at)
{
    linked *l = *at;
    *at = l->next;
    gl.DeleteProgram(l->gl);
    free(l);
    r->nprograms--;
}

static GLuint program(gv_render *r, const program_key *key)
{
    const uint32_t hash = hash_of(key, sizeof *key);
    for (linked *l = r->programs; l; l = l->next)
        if (l->hash == hash && !memcmp(&l->key, key, sizeof *key)) {
            l->used = r->clock;
            return l->gl;
        }
    if (r->nprograms >= MAX_LINKED) {
        linked **old = &r->programs;
        for (linked **l = &r->programs; *l; l = &(*l)->next)
            old = (*l)->used < (*old)->used ? l : old;
        drop_linked(r, old);
    }
    linked *l = calloc(1, sizeof *l);
    if (!l)
        return 0;
    memcpy(&l->key, key, sizeof *key);         /* with what lies between its members */
    l->hash = hash;
    l->used = r->clock;
    l->next = r->programs;
    r->programs = l;
    r->nprograms++;
    r->stats.shaders++;
    const GLuint v = compile(r, GL_VERTEX_SHADER, gv_glsl_vertex(key->vp, &key->v));
    const GLuint f = v ? compile(r, GL_FRAGMENT_SHADER, gv_glsl_fragment(key->fp, &key->v)) : 0;
    if (f) {
        GLint ok = 0;
        l->gl = gl.CreateProgram();
        gl.AttachShader(l->gl, v);
        gl.AttachShader(l->gl, f);
        gl.LinkProgram(l->gl);
        gl.GetProgramiv(l->gl, GL_LINK_STATUS, &ok);
        if (!ok) {
            char log[600] = "", line[700];
            gl.GetProgramInfoLog(l->gl, sizeof log, NULL, log);
            snprintf(line, sizeof line, "the driver refused a program; its draws are left out: %s", log);
            say(r, SAY_SHADER, line);
            gl.DeleteProgram(l->gl);
            l->gl = 0;
        }
    } else {
        say(r, SAY_SHADER, "a shader is too long; its draws are left out");
    }
    gl.DeleteShader(v);
    gl.DeleteShader(f);
    return l->gl;
}

void gv_render_drop(gv_render *r, const uam_gfx_program *p)
{
    for (linked **l = &r->programs; *l; )
        if ((*l)->key.vp == p || (*l)->key.fp == p)
            drop_linked(r, l);
        else
            l = &(*l)->next;
}

static void bind_consts(gv_render *r, unsigned stage, const float *v, uint32_t n)
{
    static float all[UAM_GFX_MAX_CONSTS * 4];
    n = v ? n < UAM_GFX_MAX_CONSTS ? n : UAM_GFX_MAX_CONSTS : 0;
    if (n)
        memcpy(all, v, n * 16u);
    memset(all + n * 4u, 0, sizeof all - n * 16u);
    if (!r->const_there[stage] || memcmp(all, r->const_now[stage], sizeof all)) {
        put_buffer(GL_UNIFORM_BUFFER, r->consts[stage], all, sizeof all, GL_STREAM_DRAW);
        memcpy(r->const_now[stage], all, sizeof all);
        r->const_there[stage] = true;
    }
    gl.BindBufferBase(GL_UNIFORM_BUFFER, GV_BIND_CONSTS + stage, r->consts[stage]);
}

/* ---- calls -------------------------------------------------------------------------------------------------------------- */

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + 1e-9 * (double)t.tv_nsec;
}

static void set(GLenum what, bool on)
{
    if (on)
        gl.Enable(what);
    else
        gl.Disable(what);
}

/* Room for new ones: what was not used longest goes, but nothing of this call. */
static void trim(gv_render *r)
{
    while (r->bytes > r->limits.gpu_bytes) {
        surf **s = NULL;
        image **i = NULL;
        buffer **b = NULL;
        uint64_t oldest = r->clock;
        for (surf **p = &r->surfs; *p; p = &(*p)->next)
            if ((*p)->used < oldest)
                oldest = (*(s = p))->used;
        for (image **p = &r->images; *p; p = &(*p)->next)
            if ((*p)->used < oldest)
                oldest = (*(i = p))->used;
        for (buffer **p = &r->buffers; *p; p = &(*p)->next)
            if ((*p)->used < oldest)
                oldest = (*(b = p))->used;
        if (b) {
            buffer *x = *b;
            *b = x->next;
            r->bytes -= x->bytes;
            gl.DeleteBuffers(1, &x->buf);
            free(x->numbers);
            free(x);
        } else if (i) {
            image *x = *i;
            *i = x->next;
            r->bytes -= x->bytes;
            gl.DeleteTextures(1, &x->tex);
            free(x);
        } else if (s) {
            surf *x = *s;
            if (x->ahead)
                store(r, x);
            *s = x->next;
            r->bytes -= x->bytes;
            gl.DeleteFramebuffers(1, &x->fbo);
            gl.DeleteTextures(1, &x->tex);
            free(x);
        } else {
            break;
        }
    }
}

/* Many small ones cost their search, not their bytes. */
#define MAX_KEPT 4096u
static void trim_count(gv_render *r)
{
    unsigned n = 0;
    for (buffer **p = &r->buffers; *p; ) {
        buffer *x = *p;
        if (++n > MAX_KEPT && x->used < r->clock) {
            *p = x->next;
            r->bytes -= x->bytes;
            gl.DeleteBuffers(1, &x->buf);
            free(x->numbers);
            free(x);
        } else {
            p = &x->next;
        }
    }
    n = 0;
    for (image **p = &r->images; *p; ) {
        image *x = *p;
        if (++n > MAX_KEPT && x->used < r->clock) {
            *p = x->next;
            r->bytes -= x->bytes;
            gl.DeleteTextures(1, &x->tex);
            free(x);
        } else {
            p = &x->next;
        }
    }
}

void gv_render_clear(gv_render *r, const uam_gfx_state *s, unsigned what, const float rgba[4],
                     uint32_t zs)
{
    r->clock++;
    r->stats.clears++;
    set(GL_SCISSOR_TEST, s->scissor_on);
    gl.Scissor(s->scissor.x, s->scissor.y, s->scissor.w, s->scissor.h);
    for (unsigned i = 0; i <= UAM_GFX_MAX_COLOR; i++) {
        const bool depth = i == UAM_GFX_MAX_COLOR;
        const uam_gfx_surface *key = depth ? &s->depth : &s->color[i];
        const bool z = what & UAM_GFX_CLEAR_DEPTH, st = what & UAM_GFX_CLEAR_STENCIL;
        if (depth ? !(z || st) : i >= s->ncolor || !(what >> i & 1))
            continue;
        const bool all = !s->scissor_on || (!s->scissor.x && !s->scissor.y && s->scissor.w >= key->w &&
                                            s->scissor.h >= key->h);
        const bool whole = depth ? key->format == UAM_GFX_D16 || (z && st && !s->stencil[0].keep)
                                 : !s->color_keep[i];
        surf *t = surface(r, key, all && whole);
        if (!t) {
            r->stats.skipped++;
            continue;
        }
        use_fbo(r, t);
        if (depth) {
            const bool d16 = key->format == UAM_GFX_D16;
            gl.DepthMask(GL_TRUE);
            gl.StencilMask(0xFFu & ~(GLuint)s->stencil[0].keep);
            gl.ClearDepth(d16 ? (zs & 0xFFFF) / 65535.0 : (zs >> 8) / 16777215.0);
            gl.ClearStencil(zs & 0xFF);
            gl.Clear((z ? (unsigned)GL_DEPTH_BUFFER_BIT : 0) |
                     (st ? (unsigned)GL_STENCIL_BUFFER_BIT : 0));
        } else {
            float v[4];
            const unsigned keep = s->color_keep[i];
            gv_surface_round(key, rgba, v);
            gl.ColorMask(!(keep & 1), !(keep & 2), !(keep & 4), !(keep & 8));
            gl.ClearBufferfv(GL_COLOR, 0, v);
        }
        drawn(r, t);
    }
    trim(r);
}

static const GLenum gl_func[] = { GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL,
                                  GL_GEQUAL, GL_ALWAYS };

/* The way of a pixel to memory. */
static void set_output(const uam_gfx_state *s)
{
    static const GLenum ops[] = { GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT,
                                  GL_INCR_WRAP, GL_DECR_WRAP };
    static const GLenum factors[] = { GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR,
        GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR, GL_DST_ALPHA,
        GL_ONE_MINUS_DST_ALPHA, GL_CONSTANT_COLOR, GL_ONE_MINUS_CONSTANT_COLOR, GL_CONSTANT_ALPHA,
        GL_ONE_MINUS_CONSTANT_ALPHA, GL_SRC_ALPHA_SATURATE };
    static const GLenum equations[] = { GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT,
                                        GL_MIN, GL_MAX };
    const bool z = s->depth.format, st = s->depth.format == UAM_GFX_D24S8 && s->stencil_test;
    set(GL_DEPTH_TEST, z && s->depth_test.test);
    gl.DepthFunc(gl_func[s->depth_test.func]);
    gl.DepthMask(s->depth_test.write);
    set(GL_STENCIL_TEST, st);
    for (unsigned i = 0; st && i < 2; i++) {
        const uam_gfx_stencil *k = &s->stencil[s->stencil_test == UAM_GFX_STENCIL_TWO_SIDED ? i : 0];
        const GLenum face = i ? GL_BACK : GL_FRONT;
        gl.StencilFuncSeparate(face, gl_func[k->func], k->ref, k->mask);
        gl.StencilOpSeparate(face, ops[k->fail], ops[k->zfail], ops[k->zpass]);
        gl.StencilMaskSeparate(face, 0xFFu & ~(GLuint)k->keep);
    }
    const uam_gfx_blend *b = &s->blend;
    for (unsigned i = 0; i < s->ncolor; i++) {
        const unsigned keep = s->color_keep[i];
        if (b->on >> i & 1)
            gl.Enablei(GL_BLEND, i);
        else
            gl.Disablei(GL_BLEND, i);
        gl.ColorMaski(i, !(keep & 1), !(keep & 2), !(keep & 4), !(keep & 8));
    }
    if (b->on) {
        gl.BlendEquationSeparate(equations[b->op_rgb], equations[b->op_a]);
        gl.BlendFuncSeparate(factors[b->src_rgb], factors[b->dst_rgb], factors[b->src_a],
                             factors[b->dst_a]);
        gl.BlendColor(b->constant[0], b->constant[1], b->constant[2], b->constant[3]);
    }
    const bool offset = s->depth_offset.slope != 0.0f || s->depth_offset.steps != 0.0f;
    set(GL_POLYGON_OFFSET_FILL, z && offset);
    gl.PolygonOffset(s->depth_offset.slope, s->depth_offset.steps);
}

/* What the driver's viewport can do it does; a larger one is drawn on the whole target, its sides
 * clipped by the shader. */
static bool own_edges(const gv_render *r, const uam_gfx_viewport *v)
{
    const float w = v->w < 0 ? -v->w : v->w, h = v->h < 0 ? -v->h : v->h;
    return w > (float)r->max_viewport[0] || h > (float)r->max_viewport[1];
}

static void set_viewport(gv_draw_block *b, const uam_gfx_state *s, bool edges, unsigned w, unsigned h)
{
    const uam_gfx_viewport *v = &s->viewport;
    if (edges) {
        gl.Viewport(0, 0, (GLsizei)w, (GLsizei)h);
        b->place[0] = v->w / (float)w;
        b->place[1] = v->h / (float)h;
        b->place[2] = (2 * v->x + v->w) / (float)w - 1;
        b->place[3] = (2 * v->y + v->h) / (float)h - 1;
    } else {
        /* a side that goes backwards: the volume turned over instead */
        gl.ViewportIndexedf(0, v->w < 0 ? v->x + v->w : v->x, v->h < 0 ? v->y + v->h : v->y,
                            v->w < 0 ? -v->w : v->w, v->h < 0 ? -v->h : v->h);
        b->place[0] = v->w < 0 ? -1 : 1;
        b->place[1] = v->h < 0 ? -1 : 1;
    }
    for (unsigned i = 0; i < 4; i++)
        if (edges)
            gl.Enable(GL_CLIP_DISTANCE0 + i);
        else
            gl.Disable(GL_CLIP_DISTANCE0 + i);
    gl.DepthRange(v->zmin, v->zmax);
    gl.ClipControl(GL_LOWER_LEFT, s->clip_z == UAM_GFX_CLIP_Z_ZERO ? GL_ZERO_TO_ONE
                                                                    : GL_NEGATIVE_ONE_TO_ONE);
}

/* As the library's lod_of. */
static int32_t lod_of(float v)
{
    if (v != v)
        return 0;
    v = v > -64.0f ? v < 64.0f ? v : 64.0f : -64.0f;
    const float x = v * 256.0f + 0.5f;
    const int32_t n = (int32_t)x;
    return (float)n > x ? n - 1 : n;
}

static void draw(gv_render *r, const uam_gfx_state *s, const uam_gfx_program *vp,
                 const uam_gfx_program *fp, const uam_gfx_consts *k, const uam_gfx_draw_info *d,
                 uint32_t corners, unsigned w, unsigned h, uint64_t area)
{
    const gv_uses vu = vp ? gv_program_uses(vp) : (gv_uses){ 0 };
    const gv_uses fu = fp ? gv_program_uses(fp) : (gv_uses){ 0 };
    program_key key;
    memset(&key, 0, sizeof key);
    key.vp = vp;
    key.fp = fp;
    gv_variant *v = &key.v;
    const bool first = vp ? vu.outputs >> UAM_GFX_OUT_ATTR(0) & 1
                          : s->stream[1].type || d->ninputs > 1 || d->fixed;
    v->attrs = fp ? fu.inputs & 0xFFFF : first;
    v->white = !fp && !first;
    v->flat = s->flat & v->attrs;
    v->ncolor = s->ncolor;
    v->blended = s->blend.on & ((1u << s->ncolor) - 1);
    v->alpha = s->alpha_test.test ? 1 + s->alpha_test.func : 0;
    v->edges = own_edges(r, &s->viewport);
    for (unsigned i = 0; i < s->ncolor; i++)
        v->floats |= (uint8_t)((s->color[i].format == UAM_GFX_RGBA32F) << i);
    for (unsigned u = 0; u < UAM_GFX_MAX_UNITS; u++)
        if ((fu.units >> u & 1) && s->tex[u].format) {
            v->shape[u] = 1 + s->tex[u].shape;
            memcpy(v->remap[u], s->tex[u].remap, 4);
        }
    const GLuint prog = program(r, &key);
    if (!prog) {
        r->stats.skipped++;
        return;
    }

    /* the targets, then what is read, which may be one of them */
    surf *to[UAM_GFX_MAX_COLOR + 1] = { NULL };
    for (unsigned i = 0; i <= UAM_GFX_MAX_COLOR; i++) {
        const uam_gfx_surface *t = i == UAM_GFX_MAX_COLOR ? &s->depth : &s->color[i];
        if (i == UAM_GFX_MAX_COLOR ? !s->depth.format : i >= s->ncolor)
            continue;
        if (!(to[i] = surface(r, t, false))) {
            r->stats.skipped++;
            goto out;
        }
        to[i]->target = true;
    }
    gv_draw_block b;
    memset(&b, 0, sizeof b);
    b.alpha_ref[0] = s->alpha_test.ref;
    b.nconsts[0] = k && k->vertex ? (int32_t)k->nvertex : 0;
    b.nconsts[1] = k && k->fragment ? (int32_t)k->nfragment : 0;
    for (unsigned i = 0; i < UAM_GFX_MAX_COLOR; i++)
        gv_surface_top(&s->color[i], b.top[i]);
    for (unsigned u = 0; u < UAM_GFX_MAX_UNITS; u++) {
        const uam_gfx_texture *t = &s->tex[u];
        if (!v->shape[u])
            continue;
        bind_texture(r, u, t);
        b.lod[u][0] = lod_of(t->lod_bias);
        b.lod[u][1] = t->lod_clamp ? lod_of(t->lod_min) : -(1 << 20);
        b.lod[u][2] = t->lod_clamp ? lod_of(t->lod_max) : 1 << 20;
        b.lod[u][3] = t->mip == UAM_GFX_MIP_NEAREST;
        b.size[u][0] = t->w;
        b.size[u][1] = t->h;
    }
    gl.BindVertexArray(r->vao);
    const buffer *list = triangles(r, s, d, corners);
    if (!list || !bind_vertices(r, s, d, vp ? vu.inputs : 1 | v->attrs << 1, list)) {
        say(r, SAY_MEMORY, "out of memory: a draw is left out");
        r->stats.skipped++;
        goto out;
    }

    gl.BindFramebuffer(GL_FRAMEBUFFER, r->fbo);
    GLenum bufs[UAM_GFX_MAX_COLOR];
    for (unsigned i = 0; i < UAM_GFX_MAX_COLOR; i++) {
        bufs[i] = to[i] ? GL_COLOR_ATTACHMENT0 + i : GL_NONE;
        gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, GL_TEXTURE_2D,
                                to[i] ? to[i]->tex : 0, 0);
    }
    const surf *z = to[UAM_GFX_MAX_COLOR];
    gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
    if (z)
        gl.FramebufferTexture2D(GL_FRAMEBUFFER, z->kind == GV_DEPTH16 ? GL_DEPTH_ATTACHMENT
                                : GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, z->tex, 0);
    gl.DrawBuffers(UAM_GFX_MAX_COLOR, bufs);
    if (gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        say(r, SAY_FRAMEBUFFER, "the driver cannot draw to a surface of the stream");
        r->stats.skipped++;
        goto out;
    }

    set_output(s);
    set_viewport(&b, s, v->edges, w, h);
    set(GL_SCISSOR_TEST, s->scissor_on);
    gl.Scissor(s->scissor.x, s->scissor.y, s->scissor.w, s->scissor.h);
    set(GL_CULL_FACE, s->cull);
    gl.CullFace(s->cull == UAM_GFX_CULL_FRONT ? GL_FRONT : s->cull == UAM_GFX_CULL_BACK ? GL_BACK
                                                                               : GL_FRONT_AND_BACK);
    /* GL sees row 0 at the bottom, where every triangle runs the other way */
    gl.FrontFace(s->front == UAM_GFX_FRONT_CCW ? GL_CW : GL_CCW);
    gl.ProvokingVertex(s->provoking == UAM_GFX_PROVOKING_FIRST ? GL_FIRST_VERTEX_CONVENTION
                                                               : GL_LAST_VERTEX_CONVENTION);
    gl.UseProgram(prog);
    bind_consts(r, 0, k ? k->vertex : NULL, k ? k->nvertex : 0);
    bind_consts(r, 1, k ? k->fragment : NULL, k ? k->nfragment : 0);
    if (memcmp(&b, &r->block_now, sizeof b)) {
        put_buffer(GL_UNIFORM_BUFFER, r->block, &b, sizeof b, GL_STREAM_DRAW);
        r->block_now = b;
    }
    gl.BindBufferBase(GL_UNIFORM_BUFFER, GV_BIND_DRAW, r->block);

    /* a draw that could keep the GPU for long goes in parts, with a look at the clock */
    const uint32_t ntri = d->prim == UAM_GFX_TRIANGLES ? corners / 3 : corners - 2;
    const bool heavy = ntri * area > UINT64_C(1) << 36;
    const uint64_t part = heavy ? (UINT64_C(1) << 34) / area : ntri;
    const uint32_t each = part < 1 ? 1 : part < ntri ? (uint32_t)part : ntri;
    const double start = heavy ? now() : 0;
    gl.BindBuffer(GL_ELEMENT_ARRAY_BUFFER, list->buf);
    for (uint32_t i = 0; i < ntri; i += each) {
        const uint32_t n = ntri - i < each ? ntri - i : each;
        gl.DrawElements(GL_TRIANGLES, (GLsizei)(n * 3), GL_UNSIGNED_INT, (const void *)(i * (uintptr_t)12));
        if (heavy) {
            gl.Finish();
            if (now() - start > r->limits.draw_seconds && n < ntri - i) {
                say(r, SAY_SLOW, "a draw took longer than --draw-seconds; the rest of it is left off");
                r->stats.cut++;
                break;
            }
        }
    }
    r->stats.triangles += ntri;
    for (unsigned i = 0; i <= UAM_GFX_MAX_COLOR; i++)
        if (to[i])
            drawn(r, to[i]);
out:
    for (unsigned i = 0; i <= UAM_GFX_MAX_COLOR; i++)
        if (to[i])
            to[i]->target = false;
    if (r->ntemps)
        gl.DeleteTextures((GLsizei)r->ntemps, r->temps);
    r->ntemps = 0;
}

void gv_render_draw(gv_render *r, const uam_gfx_state *s, const uam_gfx_program *vp,
                    const uam_gfx_program *fp, const uam_gfx_consts *k, const uam_gfx_draw_info *d)
{
    r->clock++;
    r->stats.draws++;
    if (d->count < 3 || s->viewport.w == 0.0f || s->viewport.h == 0.0f)
        return;
    unsigned w = UAM_GFX_MAX_DIM, h = UAM_GFX_MAX_DIM;
    for (unsigned i = 0; i <= s->ncolor; i++) {
        const uam_gfx_surface *t = i < s->ncolor ? &s->color[i] : &s->depth;
        if (t->format) {
            w = t->w < w ? t->w : w;
            h = t->h < h ? t->h : h;
        }
    }
    unsigned x1 = w, y1 = h, x0 = 0, y0 = 0;
    if (s->scissor_on) {
        x0 = s->scissor.x;
        y0 = s->scissor.y;
        x1 = x0 + s->scissor.w < w ? x0 + s->scissor.w : w;
        y1 = y0 + s->scissor.h < h ? y0 + s->scissor.h : h;
    }
    if (x0 >= x1 || y0 >= y1)
        return;
    draw(r, s, vp, fp, k, d, d->prim == UAM_GFX_TRIANGLES ? d->count / 3 * 3 : d->count, w, h,
         (uint64_t)(x1 - x0) * (y1 - y0));
    trim(r);
    trim_count(r);
}

/* ---- showing -------------------------------------------------------------------------------------------------------------- */

static GLuint show_program(gv_render *r)
{
    static const char vs[] = "#version 450 core\nout vec2 at;\nvoid main() {\n"
        "at = vec2(gl_VertexID == 1 ? 2.0 : 0.0, gl_VertexID == 2 ? -1.0 : 1.0);\n"
        "gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0);\n}\n";
    static const char fs[] = "#version 450 core\nin vec2 at;\nout vec4 color;\n"
        "layout(binding = 0) uniform sampler2D shown;\n"
        "void main() { color = vec4(textureLod(shown, at, 0.0).rgb, 1.0); }\n";
    char *t[2] = { malloc(sizeof vs), malloc(sizeof fs) };
    if (t[0])
        memcpy(t[0], vs, sizeof vs);
    if (t[1])
        memcpy(t[1], fs, sizeof fs);
    const GLuint v = compile(r, GL_VERTEX_SHADER, t[0]), f = compile(r, GL_FRAGMENT_SHADER, t[1]);
    const GLuint p = gl.CreateProgram();
    gl.AttachShader(p, v);
    gl.AttachShader(p, f);
    gl.LinkProgram(p);
    gl.DeleteShader(v);
    gl.DeleteShader(f);
    return p;
}

void gv_render_show(gv_render *r, const uam_gfx_surface *key, int w, int h)
{
    r->clock++;
    GLuint tex = 0;
    const gv_kind kind = gv_surface_kind(key);
    if (kind == GV_DEPTH16 || kind == GV_DEPTH24S8) {       /* its words, as the library reads them */
        uint32_t *px = calloc((size_t)key->w * key->h, sizeof *px);
        gv_render_store(r, key);
        if (px && r->reader && key->w <= r->max_texture && key->h <= r->max_texture) {
            uam_gfx_read(r->reader, key, NULL, px, key->w * (size_t)4);
            gl.DeleteTextures(1, &r->show_tex);
            gl.ActiveTexture(UPLOAD_UNIT);
            gl.GenTextures(1, &r->show_tex);
            gl.BindTexture(GL_TEXTURE_2D, r->show_tex);
            gl.TexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, key->w, key->h);
            gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, key->w, key->h, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, px);
            tex = r->show_tex;
        }
        free(px);
    } else {
        const surf *s = surface(r, key, false);
        tex = s ? s->tex : 0;
    }
    if (!r->show)
        r->show = show_program(r);
    const bool wide = (uint64_t)key->w * (unsigned)h > (uint64_t)key->h * (unsigned)w;
    const int dw = wide ? w : (int)((uint64_t)key->w * (unsigned)h / key->h);
    const int dh = wide ? (int)((uint64_t)key->h * (unsigned)w / key->w) : h;
    gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
    gl.Disable(GL_SCISSOR_TEST);
    gl.Disable(GL_DEPTH_TEST);
    gl.Disable(GL_STENCIL_TEST);
    gl.Disable(GL_CULL_FACE);
    gl.Disable(GL_BLEND);
    for (unsigned i = 0; i < 4; i++)
        gl.Disable(GL_CLIP_DISTANCE0 + i);
    gl.ColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    gl.ClipControl(GL_LOWER_LEFT, GL_NEGATIVE_ONE_TO_ONE);
    gl.ClearColor(0, 0, 0, 1);
    gl.Clear(GL_COLOR_BUFFER_BIT);
    gl.Viewport((w - dw) / 2, (h - dh) / 2, dw, dh);
    gl.DepthRange(0, 1);
    const uam_gfx_texture how = { .shape = UAM_GFX_TEX_2D, .wrap_s = UAM_GFX_WRAP_CLAMP,
        .wrap_t = UAM_GFX_WRAP_CLAMP, .mag = UAM_GFX_FILTER_LINEAR, .min = UAM_GFX_FILTER_LINEAR };
    gl.ActiveTexture(GL_TEXTURE0);
    gl.BindTexture(GL_TEXTURE_2D, tex);
    gl.BindSampler(0, sampler_of(r, &how));
    gl.UseProgram(r->show);
    gl.BindVertexArray(r->vao);
    for (unsigned i = 0; i < UAM_GFX_MAX_INPUTS; i++)
        gl.DisableVertexAttribArray(i);
    gl.DrawArrays(GL_TRIANGLES, 0, 3);
    trim(r);
}

/* ---- the renderer ------------------------------------------------------------------------------------------------------------ */

gv_render *gv_render_create(const uam_gfx_mem *mem, const gv_limits *limits, void (*say_)(const char *line))
{
    gv_render *r = calloc(1, sizeof *r);
    if (!r)
        return NULL;
    r->mem = *mem;
    r->say = say_;
    if (limits)
        r->limits = *limits;
    if (!r->limits.gpu_bytes)
        r->limits.gpu_bytes = UINT64_C(1) << 30;
    if (!(r->limits.draw_seconds > 0))
        r->limits.draw_seconds = 10;
    r->reader = uam_gfx_create(mem);
    gl.GetIntegerv(GL_MAX_VIEWPORT_DIMS, r->max_viewport);
    gl.GetIntegerv(GL_MAX_TEXTURE_SIZE, &r->max_texture);
    gl.GenVertexArrays(1, &r->vao);
    gl.BindVertexArray(r->vao);
    gl.GenFramebuffers(1, &r->fbo);
    gl.GenBuffers(UAM_GFX_MAX_INPUTS + 1, r->stream_buf);
    gl.GenBuffers(2, r->consts);
    gl.GenBuffers(1, &r->block);
    put_buffer(GL_UNIFORM_BUFFER, r->block, &r->block_now, sizeof r->block_now, GL_STREAM_DRAW);
    gl.PixelStorei(GL_PACK_ALIGNMENT, 1);
    gl.PixelStorei(GL_UNPACK_ALIGNMENT, 1);
    gl.Disable(GL_DITHER);
    return r;
}

void gv_render_reset(gv_render *r)
{
    /* nothing drawn is worth keeping: memory is forgotten too */
    for (surf *s = r->surfs, *n; s; s = n) {
        n = s->next;
        gl.DeleteFramebuffers(1, &s->fbo);
        gl.DeleteTextures(1, &s->tex);
        free(s);
    }
    for (image *i = r->images, *n; i; i = n) {
        n = i->next;
        gl.DeleteTextures(1, &i->tex);
        free(i);
    }
    for (buffer *b = r->buffers, *n; b; b = n) {
        n = b->next;
        gl.DeleteBuffers(1, &b->buf);
        free(b->numbers);
        free(b);
    }
    r->surfs = NULL;
    r->images = NULL;
    r->buffers = NULL;
    r->bytes = 0;
}

void gv_render_destroy(gv_render *r)
{
    if (!r)
        return;
    gv_render_reset(r);
    while (r->programs)
        drop_linked(r, &r->programs);
    for (sampler *s = r->samplers, *n; s; s = n) {
        n = s->next;
        gl.DeleteSamplers(1, &s->gl);
        free(s);
    }
    gl.DeleteProgram(r->show);
    gl.DeleteTextures(1, &r->show_tex);
    gl.DeleteFramebuffers(1, &r->fbo);
    gl.DeleteVertexArrays(1, &r->vao);
    gl.DeleteBuffers(UAM_GFX_MAX_INPUTS + 1, r->stream_buf);
    gl.DeleteBuffers(2, r->consts);
    gl.DeleteBuffers(1, &r->block);
    uam_gfx_destroy(r->reader);
    free(r);
}

bool gv_render_alive(gv_render *r)
{
    if (gl.GetGraphicsResetStatus() != GL_NO_ERROR) {
        say(r, SAY_LOST, "the driver gave up and lost everything drawn");
        return false;
    }
    gl_failed(r);
    return true;
}

const gv_stats *gv_render_stats(const gv_render *r) { return &r->stats; }

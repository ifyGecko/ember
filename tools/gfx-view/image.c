/*
 * image.c - Pixels and texels of the 3D library's formats, decoded for the host's graphics
 * interface. docs/gfx.md ("Memory and surfaces", "Textures", "Compressed blocks") is the
 * definition; this is written from it and shares nothing with the reference, which the viewer's
 * tests hold it against.
 *
 * Texels of 8 bits a component are kept as they are; those of 4, 5 and 6 bits and the mixtures of
 * a compressed block become 16-bit integers, within 1/131070 of their value; binary16 and binary32
 * stay.
 */
#include <stdlib.h>
#include <string.h>

#include "image.h"

uint32_t gv_word(const uint8_t *p, unsigned n, unsigned endian)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < n; i++)
        v = v << 8 | p[endian == UAM_ACC_BE ? i : n - 1 - i];
    return v;
}
static void set_word(uint8_t *p, unsigned n, unsigned endian, uint32_t v)
{
    for (unsigned i = 0; i < n; i++, v >>= 8)
        p[endian == UAM_ACC_BE ? n - 1 - i : i] = (uint8_t)v;
}

size_t gv_kind_size(gv_kind k)
{
    static const uint8_t size[GV_KINDS] = { 4, 8, 8, 16, 2, 2, 2, 2, 4 };
    return size[k];
}

/* ---- where things are ----------------------------------------------------------------------------- */

/* Read `count` units of `size` bytes that lie one after the other; one that cannot be read is zeros. */
static void read_units(const uam_gfx_mem *m, uint64_t addr, uint8_t *out, size_t count, size_t size)
{
    if (m->read(m->ctx, addr, out, count * size))
        return;
    for (size_t i = 0; i < count; i++)
        if (!m->read(m->ctx, addr + i * size, out + i * size, size))
            memset(out + i * size, 0, size);
}

/* The number of each unit of a swizzled row, from what x and y add on their own. */
typedef struct swizzle { uint32_t x[UAM_GFX_MAX_DIM]; } swizzle;
static void swizzle_row(swizzle *z, unsigned w, unsigned h)
{
    for (unsigned x = 0; x < w; x++)
        z->x[x] = uam_gfx_swizzled(x, 0, w, h);
}

/* w x h units from memory into `out`, rows without a gap. */
static void load_units(const uam_gfx_mem *m, uint64_t addr, unsigned layout, uint32_t pitch, unsigned w,
                       unsigned h, size_t size, uint8_t *out, uint8_t *raw)
{
    static swizzle z;
    if (layout == UAM_GFX_LINEAR) {
        for (unsigned y = 0; y < h; y++)
            read_units(m, addr + (uint64_t)y * pitch, out + (size_t)y * w * size, w, size);
        return;
    }
    if (layout == UAM_GFX_PACKED) {
        read_units(m, addr, out, (size_t)w * h, size);
        return;
    }
    read_units(m, addr, raw, (size_t)w * h, size);
    swizzle_row(&z, w, h);
    for (unsigned y = 0; y < h; y++) {
        const uint32_t at = uam_gfx_swizzled(0, y, w, h);
        for (unsigned x = 0; x < w; x++)
            memcpy(out + ((size_t)y * w + x) * size, raw + (size_t)(at + z.x[x]) * size, size);
    }
}

/* ---- surfaces ---------------------------------------------------------------------------------------- */

/* Which byte of a pixel in memory R, G, B and A are, of the formats of four bytes. */
static bool byte_order(unsigned format, unsigned endian, uint8_t at[4])
{
    static const uint8_t shift[4][4] = { { 16, 8, 0, 24 }, { 0, 8, 16, 24 }, { 24, 16, 8, 0 },
                                         { 8, 16, 24, 0 } };
    unsigned k;
    switch (format) {
    case UAM_GFX_A8R8G8B8: k = 0; break;
    case UAM_GFX_A8B8G8R8: k = 1; break;
    case UAM_GFX_R8G8B8A8: k = 2; break;
    case UAM_GFX_B8G8R8A8: k = 3; break;
    default: return false;
    }
    for (unsigned i = 0; i < 4; i++)
        at[i] = (uint8_t)(endian == UAM_ACC_BE ? 3 - shift[k][i] / 8 : shift[k][i] / 8);
    return true;
}

uint64_t gv_surface_bytes(const uam_gfx_surface *s)
{
    const uint64_t size = uam_gfx_format_size(s->format);
    return s->layout == UAM_GFX_LINEAR ? (uint64_t)(s->h - 1u) * s->pitch + s->w * size
                                       : (uint64_t)s->w * s->h * size;
}

gv_kind gv_surface_kind(const uam_gfx_surface *s)
{
    switch (s->format) {
    case UAM_GFX_RGBA32F:  return GV_FLOAT;
    case UAM_GFX_D16:      return GV_DEPTH16;
    case UAM_GFX_D24S8:    return GV_DEPTH24S8;
    case UAM_GFX_R5G6B5:   return GV_565;
    case UAM_GFX_A1R5G5B5: case UAM_GFX_R5G5B5A1: return GV_5551;
    case UAM_GFX_A4R4G4B4: return GV_4444;
    default:               return GV_UNORM8;
    }
}

/* n pixels between memory's form and the array's; `from` and `to` may be the same. */
static void convert(const uam_gfx_surface *s, uint8_t *to, const uint8_t *from, size_t n, bool store)
{
    uint8_t at[4];
    if (byte_order(s->format, s->endian, at)) {
        for (size_t i = 0; i < n; i++, to += 4, from += 4) {
            const uint8_t p[4] = { from[0], from[1], from[2], from[3] };
            for (unsigned c = 0; c < 4; c++)
                if (store)
                    to[at[c]] = p[c];
                else
                    to[c] = p[at[c]];
        }
        return;
    }
    const unsigned size = uam_gfx_format_size(s->format) == 2 ? 2 : 4;
    const unsigned words = s->format == UAM_GFX_RGBA32F ? 4 : 1;
    /* A from the top to the bottom, or back */
    const unsigned turn = s->format == UAM_GFX_A1R5G5B5 ? 1 : s->format == UAM_GFX_A4R4G4B4 ? 4 : 0;
    for (size_t i = 0; i < n * words; i++, to += size, from += size) {
        uint32_t v;
        uint16_t half;
        if (size == 4 && store) {
            memcpy(&v, from, 4);
            set_word(to, 4, s->endian, v);
        } else if (size == 4) {
            v = gv_word(from, 4, s->endian);
            memcpy(to, &v, 4);
        } else if (store) {
            memcpy(&half, from, 2);
            set_word(to, 2, s->endian, ((uint32_t)half >> turn | (uint32_t)half << (16 - turn)) & 0xFFFF);
        } else {
            v = gv_word(from, 2, s->endian);
            half = (uint16_t)(v << turn | v >> (16 - turn));
            memcpy(to, &half, 2);
        }
    }
}

bool gv_surface_load(const uam_gfx_mem *m, const uam_gfx_surface *s, void *px)
{
    const size_t size = uam_gfx_format_size(s->format), n = (size_t)s->w * s->h;
    uint8_t *raw = s->layout == UAM_GFX_LINEAR ? NULL : malloc(n * size);
    if (s->layout != UAM_GFX_LINEAR && !raw)
        return false;
    load_units(m, s->addr, s->layout, s->pitch, s->w, s->h, size, px, raw);
    free(raw);
    convert(s, px, px, n, false);
    return true;
}

/* Write units one after the other; what cannot be written is lost, and only that. */
static void write_units(const uam_gfx_mem *m, uint64_t addr, const uint8_t *from, size_t count, size_t size)
{
    if (m->write(m->ctx, addr, from, count * size))
        return;
    for (size_t i = 0; i < count; i++)
        m->write(m->ctx, addr + i * size, from + i * size, size);
}

bool gv_surface_store(const uam_gfx_mem *m, const uam_gfx_surface *s, const void *px)
{
    static swizzle z;
    static uint8_t row[UAM_GFX_MAX_DIM * 16];
    const size_t size = uam_gfx_format_size(s->format), n = (size_t)s->w * s->h;
    uint8_t *raw = s->layout == UAM_GFX_LINEAR ? NULL : malloc(n * size);
    const uint8_t *from = px;
    if (s->layout != UAM_GFX_LINEAR && !raw)
        return false;
    if (raw)
        swizzle_row(&z, s->w, s->h);
    for (unsigned y = 0; y < s->h; y++, from += s->w * size) {
        convert(s, row, from, s->w, true);
        if (!raw) {
            write_units(m, s->addr + (uint64_t)y * s->pitch, row, s->w, size);
            continue;
        }
        const uint32_t at = uam_gfx_swizzled(0, y, s->w, s->h);
        for (unsigned x = 0; x < s->w; x++)
            memcpy(raw + (size_t)(at + z.x[x]) * size, row + x * size, size);
    }
    if (raw)
        write_units(m, s->addr, raw, n, size);
    free(raw);
    return true;
}

/* v of 0..1 as an integer of 0..top, to nearest; a NaN: 0. */
static uint32_t to_int(float v, uint32_t top)
{
    return !(v > 0.0f) ? 0 : v >= 1.0f ? top : (uint32_t)((double)v * top + 0.5);
}

/* The bits of a format's components, R G B A; false: it holds floats. */
static bool component_bits(unsigned format, uint8_t bits[4])
{
    static const uint8_t of[][4] = {
        [UAM_GFX_A8R8G8B8] = { 8, 8, 8, 8 }, [UAM_GFX_A8B8G8R8] = { 8, 8, 8, 8 },
        [UAM_GFX_R8G8B8A8] = { 8, 8, 8, 8 }, [UAM_GFX_B8G8R8A8] = { 8, 8, 8, 8 },
        [UAM_GFX_R5G6B5] = { 5, 6, 5, 0 },   [UAM_GFX_A1R5G5B5] = { 5, 5, 5, 1 },
        [UAM_GFX_R5G5B5A1] = { 5, 5, 5, 1 }, [UAM_GFX_A4R4G4B4] = { 4, 4, 4, 4 },
        [UAM_GFX_L8] = { 8, 8, 8, 0 },       [UAM_GFX_A8] = { 0, 0, 0, 8 },
        [UAM_GFX_A8L8] = { 8, 8, 8, 8 },     [UAM_GFX_L16] = { 16, 16, 16, 0 },
        [UAM_GFX_R8] = { 8, 0, 0, 0 },       [UAM_GFX_G8R8] = { 8, 8, 0, 0 },
        [UAM_GFX_G16R16] = { 16, 16, 0, 0 }, [UAM_GFX_BC1] = { 5, 6, 5, 1 },
        [UAM_GFX_BC2] = { 5, 6, 5, 4 },      [UAM_GFX_BC3] = { 5, 6, 5, 8 },
    };
    memcpy(bits, of[format < sizeof of / sizeof of[0] ? format : 0], 4);
    return bits[0] | bits[3];
}

void gv_surface_round(const uam_gfx_surface *s, const float rgba[4], float out[4])
{
    uint8_t bits[4];
    if (!component_bits(s->format, bits)) {
        memcpy(out, rgba, 4 * sizeof *out);
        return;
    }
    for (unsigned c = 0; c < 4; c++) {
        const uint32_t top = (1u << bits[c]) - 1;
        out[c] = top ? (float)to_int(rgba[c], top) / (float)top : 1.0f;
    }
}

void gv_surface_top(const uam_gfx_surface *s, float top[4])
{
    uint8_t bits[4];
    component_bits(s->format, bits);
    for (unsigned c = 0; c < 4; c++)
        top[c] = bits[c] ? (float)((1u << bits[c]) - 1) : 1.0f;
}

/* ---- textures ------------------------------------------------------------------------------------------- */

static unsigned units(unsigned format, unsigned n) { return uam_gfx_format_block(format) == 4 ? (n + 3) / 4 : n; }

unsigned gv_texture_levels(const uam_gfx_texture *t)
{
    unsigned n = 1;
    while (n < t->levels && (t->w > t->h ? t->w : t->h) >> n)
        n++;
    return n;
}

/* Bytes from an image's first to level `level`. */
static uint64_t level_at(const uam_gfx_texture *t, unsigned level)
{
    uint64_t at = 0;
    for (unsigned i = 0; i < level; i++) {
        const uint64_t w = units(t->format, gv_level_side(t->w, i)), h = units(t->format, gv_level_side(t->h, i));
        at += h * (t->layout == UAM_GFX_LINEAR ? t->pitch : w * uam_gfx_format_size(t->format));
    }
    return at;
}

uint64_t gv_texture_bytes(const uam_gfx_texture *t, unsigned levels)
{
    return level_at(t, levels) + (t->shape == UAM_GFX_TEX_CUBE ? 5 * (uint64_t)t->face_pitch : 0);
}

size_t gv_texture_room(const uam_gfx_texture *t)
{
    return 2 * (size_t)units(t->format, t->w) * units(t->format, t->h) * uam_gfx_format_size(t->format);
}

gv_kind gv_texture_kind(unsigned format)
{
    switch (format) {
    case UAM_GFX_R16F: case UAM_GFX_RG16F: case UAM_GFX_RGBA16F: return GV_HALF;
    case UAM_GFX_R32F: case UAM_GFX_RGBA32F:                     return GV_FLOAT;
    case UAM_GFX_R5G6B5: case UAM_GFX_A1R5G5B5: case UAM_GFX_R5G5B5A1: case UAM_GFX_A4R4G4B4:
    case UAM_GFX_L16: case UAM_GFX_G16R16: case UAM_GFX_BC1: case UAM_GFX_BC2: case UAM_GFX_BC3:
        return GV_UNORM16;
    default:
        return GV_UNORM8;
    }
}

/* n / d as 16 bits, to nearest. */
static uint16_t share(uint32_t n, uint32_t d) { return (uint16_t)((n * 65535ull * 2 + d) / (2 * d)); }

/* The 16 texels of a compressed block, row by row. */
static void decode_block(unsigned format, const uint8_t *b, uint16_t out[16][4])
{
    const uint8_t *colours = format == UAM_GFX_BC1 ? b : b + 8;
    const uint32_t e[2] = { gv_word(colours, 2, UAM_ACC_LE), gv_word(colours + 2, 2, UAM_ACC_LE) };
    const uint32_t codes = gv_word(colours + 4, 4, UAM_ACC_LE);
    const bool four = format != UAM_GFX_BC1 || e[0] > e[1];
    uint16_t palette[4][4];
    for (unsigned c = 0; c < 3; c++) {
        const uint32_t m = c == 1 ? 63 : 31, shift = c == 0 ? 11 : c == 1 ? 5 : 0;
        const uint32_t p = e[0] >> shift & m, q = e[1] >> shift & m;
        palette[0][c] = share(p, m);
        palette[1][c] = share(q, m);
        palette[2][c] = four ? share(2 * p + q, 3 * m) : share(p + q, 2 * m);
        palette[3][c] = four ? share(p + 2 * q, 3 * m) : 0;
    }
    for (unsigned i = 0; i < 4; i++)
        palette[i][3] = i == 3 && !four ? 0 : 65535;
    uint16_t alpha[8] = { 0 };
    uint64_t which = 0;
    if (format == UAM_GFX_BC3) {
        const uint32_t p = b[0], q = b[1];
        alpha[0] = share(p, 255);
        alpha[1] = share(q, 255);
        for (unsigned i = 2; i < 8; i++)
            alpha[i] = p > q ? share((8 - i) * p + (i - 1) * q, 7 * 255)
                     : i < 6 ? share((6 - i) * p + (i - 1) * q, 5 * 255) : i == 6 ? 0 : 65535;
        which = gv_word(b + 2, 2, UAM_ACC_LE) | (uint64_t)gv_word(b + 4, 4, UAM_ACC_LE) << 16;
    }
    for (unsigned i = 0; i < 16; i++) {
        memcpy(out[i], palette[codes >> 2 * i & 3], sizeof out[i]);
        if (format == UAM_GFX_BC2)
            out[i][3] = share(b[i / 2] >> 4 * (i & 1) & 15, 15);
        if (format == UAM_GFX_BC3)
            out[i][3] = alpha[which >> 3 * i & 7];
    }
}

/* n texels of a format that is not compressed. */
static void decode(const uam_gfx_texture *t, const uint8_t *p, void *px, size_t n)
{
    const unsigned size = (unsigned)uam_gfx_format_size(t->format);
    uint8_t at[4], *b = px;
    uint16_t *h = px;
    uint32_t *f = px;
    if (byte_order(t->format, t->endian, at)) {
        for (size_t i = 0; i < n; i++, p += 4, b += 4)
            for (unsigned c = 0; c < 4; c++)
                b[c] = p[at[c]];
        return;
    }
#define EACH(to, r, g, bl, a) do {                                          \
        for (size_t i = 0; i < n; i++, p += size, (to) += 4) {              \
            const uint32_t v = size <= 4 ? gv_word(p, size, t->endian) : 0; \
            (to)[0] = (r); (to)[1] = (g); (to)[2] = (bl); (to)[3] = (a);    \
            (void)v;                                                        \
        }                                                                   \
    } while (0)
#define F8(s)      (uint8_t)(v >> (s))
#define F16(s)     (uint16_t)(v >> (s))
#define PART(s, m) share(v >> (s) & (m), (m))
#define W(i, m)    gv_word(p + (i) * (m), (m), t->endian)
    switch (t->format) {
    case UAM_GFX_L8:       EACH(b, F8(0), F8(0), F8(0), 255); break;
    case UAM_GFX_A8:       EACH(b, 0, 0, 0, F8(0)); break;
    case UAM_GFX_A8L8:     EACH(b, F8(0), F8(0), F8(0), F8(8)); break;
    case UAM_GFX_R8:       EACH(b, F8(0), 0, 0, 255); break;
    case UAM_GFX_G8R8:     EACH(b, F8(0), F8(8), 0, 255); break;
    case UAM_GFX_R5G6B5:   EACH(h, PART(11, 31), PART(5, 63), PART(0, 31), 65535); break;
    case UAM_GFX_A1R5G5B5: EACH(h, PART(10, 31), PART(5, 31), PART(0, 31), PART(15, 1)); break;
    case UAM_GFX_R5G5B5A1: EACH(h, PART(11, 31), PART(6, 31), PART(1, 31), PART(0, 1)); break;
    case UAM_GFX_A4R4G4B4: EACH(h, PART(8, 15), PART(4, 15), PART(0, 15), PART(12, 15)); break;
    case UAM_GFX_L16:      EACH(h, F16(0), F16(0), F16(0), 65535); break;
    case UAM_GFX_G16R16:   EACH(h, F16(0), F16(16), 0, 65535); break;
    case UAM_GFX_R16F:     EACH(h, (uint16_t)W(0, 2), 0, 0, 0x3C00); break;
    case UAM_GFX_RG16F:    EACH(h, (uint16_t)W(0, 2), (uint16_t)W(1, 2), 0, 0x3C00); break;
    case UAM_GFX_RGBA16F:
        EACH(h, (uint16_t)W(0, 2), (uint16_t)W(1, 2), (uint16_t)W(2, 2), (uint16_t)W(3, 2));
        break;
    case UAM_GFX_R32F:     EACH(f, W(0, 4), 0, 0, 0x3F800000); break;
    default:               EACH(f, W(0, 4), W(1, 4), W(2, 4), W(3, 4)); break;      /* RGBA32F */
    }
#undef EACH
#undef F8
#undef F16
#undef PART
#undef W
}

void gv_texture_load(const uam_gfx_mem *m, const uam_gfx_texture *t, unsigned face, unsigned level,
                     void *px, uint8_t *raw)
{
    const unsigned w = gv_level_side(t->w, level), h = gv_level_side(t->h, level);
    const unsigned uw = units(t->format, w), uh = units(t->format, h);
    const size_t size = uam_gfx_format_size(t->format);
    const uint64_t at = t->addr + (uint64_t)face * t->face_pitch + level_at(t, level);
    /* the second half of `raw` is for the swizzle */
    load_units(m, at, t->layout, t->pitch, uw, uh, size, raw, raw + (size_t)uw * uh * size);
    if (uam_gfx_format_block(t->format) == 1) {
        decode(t, raw, px, (size_t)w * h);
        return;
    }
    uint16_t *out = px, texels[16][4];
    for (unsigned by = 0; by < uh; by++)
        for (unsigned bx = 0; bx < uw; bx++) {
            decode_block(t->format, raw + ((size_t)by * uw + bx) * size, texels);
            for (unsigned i = 0; i < 16; i++) {
                const unsigned x = 4 * bx + i % 4, y = 4 * by + i / 4;
                if (x < w && y < h)
                    memcpy(out + ((size_t)y * w + x) * 4, texels[i], sizeof texels[i]);
            }
        }
}

void gv_texture_border(const uam_gfx_texture *t, float out[4])
{
    uint8_t bits[4];
    const bool ints = component_bits(t->format, bits);
    const unsigned floats = t->format == UAM_GFX_R16F || t->format == UAM_GFX_R32F ? 1
                          : t->format == UAM_GFX_RG16F ? 2 : 4;
    for (unsigned c = 0; c < 4; c++) {
        const uint32_t top = ints ? (1u << bits[c]) - 1 : 0;
        out[c] = ints && top ? (float)to_int(t->border[c], top) / (float)top
               : !ints && c < floats ? t->border[c] : c == 3 ? 1.0f : 0.0f;
    }
}

/* ---- vertices --------------------------------------------------------------------------------------------- */

static unsigned word_bytes(unsigned type)
{
    return type == UAM_GFX_V_F32 || type == UAM_GFX_V_SNORM_10_11_11 ? 4
         : type == UAM_GFX_V_UNORM8 || type == UAM_GFX_V_UINT8 ? 1 : 2;
}

size_t gv_element_bytes(const uam_gfx_stream *t)
{
    return t->type == UAM_GFX_V_SNORM_10_11_11 ? 4 : (size_t)word_bytes(t->type) * t->ncomp;
}

/* The low `bits` bits, signed, over the largest value, not below -1. */
static float snorm(uint32_t v, unsigned bits)
{
    const int32_t n = (int32_t)(v << (32 - bits)) >> (32 - bits);
    const float f = (float)n / (float)((1 << (bits - 1)) - 1);
    return f > -1.0f ? f : -1.0f;
}

static float half_value(uint32_t h)
{
    const uint32_t sign = (h & 0x8000) << 16, e = h >> 10 & 31, m = h & 0x3FF;
    uint32_t b = sign | (e == 31 ? 0x7F800000 | m << 13 : (e + 112) << 23 | m << 13);
    float v;
    if (!e) {
        v = (float)m * 0x1p-24f;
        return sign ? -v : v;
    }
    memcpy(&v, &b, sizeof v);
    return v;
}

void gv_element(const uam_gfx_stream *t, const uint8_t *bytes, float v[4])
{
    const unsigned n = word_bytes(t->type);
    v[0] = v[1] = v[2] = 0.0f;
    v[3] = 1.0f;
    if (t->type == UAM_GFX_V_SNORM_10_11_11) {
        const uint32_t w = gv_word(bytes, 4, t->endian);
        v[0] = snorm(w, 11);
        v[1] = snorm(w >> 11, 11);
        v[2] = snorm(w >> 22, 10);
        return;
    }
    for (unsigned c = 0; c < t->ncomp; c++) {
        const uint32_t w = gv_word(bytes + c * n, n, t->endian);
        switch (t->type) {
        case UAM_GFX_V_F32:     memcpy(&v[c], &w, sizeof w); break;
        case UAM_GFX_V_F16:     v[c] = half_value(w); break;
        case UAM_GFX_V_SNORM16: v[c] = snorm(w, 16); break;
        case UAM_GFX_V_SINT16:  v[c] = (float)(int16_t)w; break;
        case UAM_GFX_V_UNORM8:  v[c] = (float)w / 255.0f; break;
        default:                v[c] = (float)w; break;
        }
    }
}

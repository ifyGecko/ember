/*
 * codec.c - Pixel formats of the 3D library (uam/gfx.h): where the components of a word are, a
 * colour as a pixel's bytes and back, and the texels of compressed blocks. docs/gfx.md defines
 * it to the bit ("Memory and surfaces", "Textures", "Compressed blocks"); a change here is a
 * change there and of the golden frames. Arithmetic: gfx_int.h's rules.
 */
#include "gfx_int.h"

/* A compressed colour is a multiple of 1/6 of its endpoints' step, a BC3 alpha of 1/35, so that
 * every interpolated value is an integer and nothing is rounded before the sample is. */
#define BC_COLOR { 11, 5, 6 }, { 5, 6, 6 }, { 0, 5, 6 }

static const uam_gfxi_codec codecs[] = {
    [UAM_GFX_A8R8G8B8] = { 4, 0, 0, { { 16, 8, 1 }, { 8, 8, 1 }, { 0, 8, 1 }, { 24, 8, 1 } } },
    [UAM_GFX_A8B8G8R8] = { 4, 0, 0, { { 0, 8, 1 }, { 8, 8, 1 }, { 16, 8, 1 }, { 24, 8, 1 } } },
    [UAM_GFX_R8G8B8A8] = { 4, 0, 0, { { 24, 8, 1 }, { 16, 8, 1 }, { 8, 8, 1 }, { 0, 8, 1 } } },
    [UAM_GFX_B8G8R8A8] = { 4, 0, 0, { { 8, 8, 1 }, { 16, 8, 1 }, { 24, 8, 1 }, { 0, 8, 1 } } },
    [UAM_GFX_R5G6B5]   = { 2, 0, 0, { { 11, 5, 1 }, { 5, 6, 1 }, { 0, 5, 1 }, { 0, 0, 0 } } },
    [UAM_GFX_A1R5G5B5] = { 2, 0, 0, { { 10, 5, 1 }, { 5, 5, 1 }, { 0, 5, 1 }, { 15, 1, 1 } } },
    [UAM_GFX_R5G5B5A1] = { 2, 0, 0, { { 11, 5, 1 }, { 6, 5, 1 }, { 1, 5, 1 }, { 0, 1, 1 } } },
    [UAM_GFX_A4R4G4B4] = { 2, 0, 0, { { 8, 4, 1 }, { 4, 4, 1 }, { 0, 4, 1 }, { 12, 4, 1 } } },
    [UAM_GFX_L8]       = { 1, 0, 0, { { 0, 8, 1 }, { 0, 8, 1 }, { 0, 8, 1 }, { 0, 0, 0 } } },
    [UAM_GFX_A8]       = { 1, 0, 0, { { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 8, 1 } } },
    [UAM_GFX_A8L8]     = { 2, 0, 0, { { 0, 8, 1 }, { 0, 8, 1 }, { 0, 8, 1 }, { 8, 8, 1 } } },
    [UAM_GFX_L16]      = { 2, 0, 0, { { 0, 16, 1 }, { 0, 16, 1 }, { 0, 16, 1 }, { 0, 0, 0 } } },
    [UAM_GFX_R8]       = { 1, 0, 0, { { 0, 8, 1 }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 } } },
    [UAM_GFX_G8R8]     = { 2, 0, 0, { { 0, 8, 1 }, { 8, 8, 1 }, { 0, 0, 0 }, { 0, 0, 0 } } },
    [UAM_GFX_G16R16]   = { 4, 0, 0, { { 0, 16, 1 }, { 16, 16, 1 }, { 0, 0, 0 }, { 0, 0, 0 } } },
    [UAM_GFX_R16F]     = { 2, 1, 0, { { 0, 0, 0 } } },
    [UAM_GFX_RG16F]    = { 4, 2, 0, { { 0, 0, 0 } } },
    [UAM_GFX_RGBA16F]  = { 8, 4, 0, { { 0, 0, 0 } } },
    [UAM_GFX_R32F]     = { 4, 1, 0, { { 0, 0, 0 } } },
    [UAM_GFX_RGBA32F]  = { 16, 4, 0, { { 0, 0, 0 } } },
    [UAM_GFX_BC1]      = { 8, 0, 1, { BC_COLOR, { 0, 1, 1 } } },
    [UAM_GFX_BC2]      = { 16, 0, 2, { BC_COLOR, { 0, 4, 1 } } },
    [UAM_GFX_BC3]      = { 16, 0, 3, { BC_COLOR, { 0, 8, 35 } } },
};

const uam_gfxi_codec *uam_gfxi_codec_of(unsigned format)
{
    return format < UAM_ARRAY_LEN(codecs) && codecs[format].size ? &codecs[format] : NULL;
}

size_t uam_gfx_format_size(unsigned format)
{
    const uam_gfxi_codec *k = uam_gfxi_codec_of(format);
    return k ? k->size : format == UAM_GFX_D16 ? 2 : format == UAM_GFX_D24S8 ? 4 : 0;
}

unsigned uam_gfx_format_block(unsigned format)
{
    const uam_gfxi_codec *k = uam_gfxi_codec_of(format);
    return k && k->block ? 4 : uam_gfx_format_size(format) ? 1 : 0;
}

bool uam_gfxi_is_color(unsigned format)
{
    switch (format) {
    case UAM_GFX_A8R8G8B8: case UAM_GFX_A8B8G8R8: case UAM_GFX_R8G8B8A8: case UAM_GFX_B8G8R8A8:
    case UAM_GFX_R5G6B5: case UAM_GFX_A1R5G5B5: case UAM_GFX_R5G5B5A1: case UAM_GFX_A4R4G4B4:
    case UAM_GFX_RGBA32F:
        return true;
    default:
        return false;
    }
}

bool uam_gfxi_is_depth(unsigned format)
{
    return format == UAM_GFX_D16 || format == UAM_GFX_D24S8;
}

/* ---- pixels of a target ------------------------------------------------------------------------ */

void uam_gfxi_encode(const uam_gfx_surface *s, const float rgba[4], uint8_t *px)
{
    const uam_gfxi_codec *k = &codecs[s->format];
    if (k->nfloat) {
        for (unsigned i = 0; i < 4; i++)
            uam_gfxi_put(px + 4 * i, 4, s->endian, uam_gfxi_store_bits(rgba[i]));
        return;
    }
    uint32_t word = 0;
    for (unsigned i = 0; i < 4; i++)
        if (k->c[i].bits)
            word |= uam_gfxi_unorm(rgba[i], k->c[i].bits) << k->c[i].shift;
    uam_gfxi_put(px, k->size, s->endian, word);
}

void uam_gfxi_keep_bytes(const uam_gfx_surface *s, unsigned keep, uint8_t *px)
{
    const uam_gfxi_codec *k = &codecs[s->format];
    uint32_t word = 0;
    for (unsigned i = 0; i < 4; i++) {
        if (k->nfloat)
            uam_gfxi_put(px + 4 * i, 4, s->endian, keep >> i & 1 ? UINT32_MAX : 0);
        else if (keep >> i & 1)
            word |= ((UINT32_C(1) << k->c[i].bits) - 1) << k->c[i].shift;
    }
    if (!k->nfloat)
        uam_gfxi_put(px, k->size, s->endian, word);
}

/* ---- texels ---------------------------------------------------------------------------------------- */

/* What a component that is not there counts as, a texel's own way: 0, and 1 for A. */
static uint32_t absent(const uam_gfxi_codec *k, unsigned i)
{
    return i < 3 ? 0 : k->nfloat ? uam_gfxi_bits(1.0f) : 1;
}

void uam_gfxi_decode(const uam_gfxi_codec *k, unsigned endian, const uint8_t *px, uint32_t c[4])
{
    if (k->nfloat) {
        const unsigned n = k->size / k->nfloat;
        for (unsigned i = 0; i < 4; i++) {
            const uint32_t v = i < k->nfloat ? uam_gfxi_get(px + i * n, n, endian) : 0;
            c[i] = i >= k->nfloat ? absent(k, i) : n == 4 ? v : uam_gfxi_bits(uam_gfxi_from_half(v));
        }
        return;
    }
    const uint32_t v = uam_gfxi_get(px, k->size, endian);
    for (unsigned i = 0; i < 4; i++)
        c[i] = k->c[i].bits ? v >> k->c[i].shift & ((UINT32_C(1) << k->c[i].bits) - 1) : absent(k, i);
}

void uam_gfxi_decode_border(const uam_gfxi_codec *k, const float rgba[4], uint32_t c[4])
{
    for (unsigned i = 0; i < 4; i++)
        c[i] = k->nfloat ? i < k->nfloat ? uam_gfxi_bits(rgba[i]) : absent(k, i)
             : k->c[i].bits ? uam_gfxi_unorm(rgba[i], k->c[i].bits) * k->c[i].unit : absent(k, i);
}

/* BC3's alpha, in 1/35: two endpoints and 16 places of 3 bits. */
static uint32_t alpha3(const uint8_t *b, unsigned place)
{
    const uint32_t a0 = b[0], a1 = b[1];
    const unsigned bit = 3 * place, at = 2 + bit / 8;
    const uint32_t two = b[at] | (at < 7 ? (uint32_t)b[at + 1] << 8 : 0);
    const uint32_t i = two >> bit % 8 & 7;
    if (i < 2)
        return 35 * b[i];
    if (a0 > a1)
        return 5 * ((8 - i) * a0 + (i - 1) * a1);
    return i < 6 ? 7 * ((6 - i) * a0 + (i - 1) * a1) : i == 6 ? 0 : 35 * 255;
}

void uam_gfxi_decode_block(const uam_gfxi_codec *k, const uint8_t *b, unsigned x, unsigned y,
                           uint32_t c[4])
{
    const uint8_t *q = b + (k->block > 1 ? 8 : 0);      /* the colours; an alpha block is before */
    const uint32_t e0 = uam_gfxi_get(q, 2, UAM_ACC_LE), e1 = uam_gfxi_get(q + 2, 2, UAM_ACC_LE);
    const unsigned i = q[4 + y] >> 2 * x & 3;
    const bool three = k->block == 1 && e0 <= e1;       /* three colours and nothing */
    /* the weights of the endpoints, of 6 */
    static const uint8_t four_w[4][2] = { { 6, 0 }, { 0, 6 }, { 4, 2 }, { 2, 4 } };
    static const uint8_t three_w[4][2] = { { 6, 0 }, { 0, 6 }, { 3, 3 }, { 0, 0 } };
    const uint8_t *w = three ? three_w[i] : four_w[i];
    for (unsigned n = 0; n < 3; n++) {
        const uint32_t mask = (UINT32_C(1) << k->c[n].bits) - 1;
        c[n] = (e0 >> k->c[n].shift & mask) * w[0] + (e1 >> k->c[n].shift & mask) * w[1];
    }
    c[3] = k->block == 1 ? !(three && i == 3)
         : k->block == 2 ? b[2 * y + x / 2] >> 4 * (x & 1) & 15 : alpha3(b, 4 * y + x);
}

/* ---- the swizzled layout ---------------------------------------------------------------------------- */

uint32_t uam_gfx_swizzled(unsigned x, unsigned y, unsigned w, unsigned h)
{
    uint32_t at = 0;
    unsigned n = 0;
    for (uint32_t bit = 1; bit < w || bit < h; bit <<= 1) {
        if (bit < w)
            at |= (uint32_t)((x & bit) != 0) << n++;
        if (bit < h)
            at |= (uint32_t)((y & bit) != 0) << n++;
    }
    return at;
}

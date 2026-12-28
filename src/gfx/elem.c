/*
 * elem.c - The functions of the 3D library's shader programs (uam/gfx_ir.h) that are more
 * than one operation of the host: square root, 2^x, log2, sine and cosine, floor, and the
 * 16-bit float. Arithmetic: gfx_int.h's rules. docs/gfx.md, "Functions", defines each to the
 * bit in words; a change here is a change there and of the golden frames.
 *
 * Each cuts its argument down with integers or with a subtraction that is exact, and then sums
 * the function's power series in binary32, innermost term first. The coefficients are
 * the series' own, rounded to binary32, written in hexadecimal so that no compiler rounds them.
 */
#include "gfx_int.h"

#define NAN_VALUE uam_gfxi_float(UAM_GFXI_NAN)
#define INF_VALUE uam_gfxi_float(0x7F800000)

/* 2^e for a normal binary32. */
static float pow2(int e)
{
    return uam_gfxi_float((uint32_t)(e + 127) << 23);
}

/* A positive finite value as m * 2^e, 2^23 <= m < 2^24. */
static uint32_t split(float v, int *e)
{
    const uint32_t b = uam_gfxi_bits(v);
    uint32_t m = b & 0x7FFFFF;
    int x = (int)(b >> 23);
    if (x) {
        m |= 0x800000;
    } else {
        x = 1;
        while (!(m & 0x800000)) {
            m <<= 1;
            x--;
        }
    }
    *e = x - 150;
    return m;
}

float uam_gfxi_floor(float v)
{
    /* from 2^23 on every value is an integer; a zero keeps its sign */
    if (!(v > -0x1p23f && v < 0x1p23f) || v == 0.0f)
        return v != v ? NAN_VALUE : v;
    const float t = (float)(int32_t)v;
    return t > v ? t - 1.0f : t;
}

float uam_gfxi_sqrt(float v)
{
    if (!(v > 0.0f))
        return v == 0.0f ? v : NAN_VALUE;
    if (uam_gfxi_bits(v) == 0x7F800000)
        return v;
    int e;
    uint64_t m = split(v, &e);
    /* v = m * 2^e with e even and 2^46 <= m < 2^48: the root of m has 24 bits */
    const int s = e & 1 ? 23 : 24;
    m <<= s;
    e -= s;
    /* a root near enough by Newton's steps for 1 / sqrt, then the exact one in integers */
    const float f = (float)m;
    float y = uam_gfxi_float(0x5F375A86u - (uam_gfxi_bits(f) >> 1));
    for (unsigned i = 0; i < 3; i++)
        y = y * (1.5f - 0.5f * f * y * y);
    uint64_t r = (uint64_t)(f * y);
    while (r * r > m)
        r--;
    while ((r + 1) * (r + 1) <= m)
        r++;
    if (m - r * r > r)      /* above r + 1/2, which no root of an integer is */
        r++;
    return (float)r * pow2(e / 2);
}

float uam_gfxi_rsq(float v)
{
    if (v == 0.0f)
        return INF_VALUE;
    return 1.0f / uam_gfxi_sqrt(v);
}

float uam_gfxi_ex2(float v)
{
    if (v != v)
        return NAN_VALUE;
    if (v >= 128.0f)
        return INF_VALUE;
    if (v < -150.0f)
        return 0.0f;
    const float n = uam_gfxi_floor(v + 0.5f), f = v - n;
    const float p = 1.0f + f * (0x1.62e43p-1f + f * (0x1.ebfbep-3f + f * (0x1.c6b08ep-5f +
                    f * (0x1.3b2ab6p-7f + f * (0x1.5d87fep-10f + f * (0x1.430912p-13f +
                    f * 0x1.ffcbfcp-17f))))));
    /* in two steps, of which only the last can round */
    const int e = (int)n, half = e / 2;
    return p * pow2(half) * pow2(e - half);
}

float uam_gfxi_lg2(float v)
{
    if (!(v > 0.0f))
        return v == 0.0f ? -INF_VALUE : NAN_VALUE;
    if (uam_gfxi_bits(v) == 0x7F800000)
        return v;
    int e;
    const uint32_t b = split(v, &e);
    e += 23;
    float m = uam_gfxi_float((b & 0x7FFFFF) | 0x3F800000);     /* v = m * 2^e */
    if (b > 0xB504F3) {                                 /* m above the root of 2 */
        m = m * 0.5f;
        e++;
    }
    /* log m = 2 artanh s */
    const float t = m - 1.0f, s = t / (t + 2.0f), z = s * s;
    const float l = s * (0x1.715476p+1f + z * (0x1.ec709ep-1f + z * (0x1.2776c6p-1f +
                    z * (0x1.a61762p-2f + z * 0x1.484b14p-2f))));
    return (float)e + l;
}

float uam_gfxi_pow(float a, float b)
{
    if (b == 0.0f)
        return 1.0f;
    return uam_gfxi_ex2(b * uam_gfxi_lg2(a));
}

/* |v| - q * pi/2 for the integer q nearest to |v| / (pi/2), with q mod 4 in *quadrant; v is
 * finite. |v| up to pi/4 is returned as it is. */
static float reduce(float v, unsigned *quadrant)
{
    /* 2 / pi, a word 0 and then the bits after the binary point */
    static const uint32_t inv[8] = { 0, 0xA2F9836E, 0x4E441529, 0xFC2757D1, 0xF534DDC0,
                                     0xDB629599, 0x3C439041, 0xFE5163AB };
    *quadrant = 0;
    if (v <= 0x1.921fb6p-1f)
        return v;
    int e;
    const uint64_t m = split(v, &e);        /* -24 <= e <= 104 */
    /* the product with 2 / pi in turns: 2 bits before the point (the rest are whole turns) and
     * 94 after it. The bits of 2 / pi that count begin at start. */
    const unsigned start = (unsigned)(e + 30), i = start / 32, sh = start % 32;
    uint32_t w[3];
    for (unsigned k = 0; k < 3; k++)
        w[k] = (uint32_t)(((uint64_t)inv[i + k] << 32 | inv[i + k + 1]) >> (32 - sh));
    const uint64_t lo = m * w[2], mid = m * w[1] + (lo >> 32);
    const uint32_t hi = (uint32_t)(m * w[0] + (mid >> 32));
    const uint64_t top = (uint64_t)hi << 32 | (uint32_t)mid;
    uint64_t frac = top << 2 | (uint32_t)lo >> 30;      /* of a quarter turn, 2^64 for 1 */
    *quadrant = (unsigned)(top >> 62);
    const bool above = frac >> 63;
    if (above) {
        *quadrant = (*quadrant + 1) & 3;
        frac = ~frac + 1;
    }
    const float r = (float)frac * 0x1.921fb6p-64f;      /* pi/2 * 2^-64 */
    return above ? -r : r;
}

/* On -pi/4 .. pi/4. */
static float sin_series(float r)
{
    const float z = r * r;
    return r + r * z * (-0x1.555556p-3f + z * (0x1.111112p-7f + z * (-0x1.a01a02p-13f +
                    z * 0x1.71de3ap-19f)));
}
static float cos_series(float r)
{
    const float z = r * r;
    return 1.0f + z * (-0.5f + z * (0x1.555556p-5f + z * (-0x1.6c16c2p-10f +
                    z * (0x1.a01a02p-16f + z * -0x1.27e4fcp-22f))));
}

/* The sine of a quarter turn's q-th multiple plus r. */
static float turned(unsigned q, float r)
{
    const float v = q & 1 ? cos_series(r) : sin_series(r);
    return q & 2 ? -v : v;
}

float uam_gfxi_sin(float v)
{
    if (!(v > -INF_VALUE && v < INF_VALUE))
        return NAN_VALUE;
    unsigned q;
    const bool minus = uam_gfxi_bits(v) >> 31;
    const float r = reduce(minus ? -v : v, &q), s = turned(q, r);
    return minus ? -s : s;
}

float uam_gfxi_cos(float v)
{
    if (!(v > -INF_VALUE && v < INF_VALUE))
        return NAN_VALUE;
    unsigned q;
    const float r = reduce(uam_gfxi_bits(v) >> 31 ? -v : v, &q);
    return turned(q + 1, r);
}

uint32_t uam_gfxi_to_half(float v)
{
    const uint32_t b = uam_gfxi_bits(v), a = b & 0x7FFFFFFF, sign = b >> 16 & 0x8000;
    if (a > 0x7F800000)
        return 0x7E00;
    if (a >= 0x477FF000)                /* 65520: half way to 2^16 */
        return sign | 0x7C00;
    const uint32_t e = a >> 23;
    if (e < 102)                        /* below 2^-25 */
        return sign;
    uint32_t m, shift;
    if (e >= 113) {
        m = a - (112u << 23);
        shift = 13;
    } else {                            /* the result is subnormal, in units of 2^-24 */
        m = (a & 0x7FFFFF) | 0x800000;
        shift = 126 - e;
    }
    const uint32_t h = m >> shift, rest = m & ((UINT32_C(1) << shift) - 1);
    const uint32_t tie = UINT32_C(1) << (shift - 1);
    return sign | (h + (rest > tie || (rest == tie && (h & 1))));
}

float uam_gfxi_from_half(uint32_t h)
{
    const uint32_t sign = (h & 0x8000) << 16, e = h >> 10 & 31, m = h & 0x3FF;
    if (e == 31)
        return m ? NAN_VALUE : uam_gfxi_float(sign | 0x7F800000);
    if (e)
        return uam_gfxi_float(sign | (e + 112) << 23 | m << 13);
    const float v = (float)(int32_t)m * 0x1p-24f;
    return sign ? -v : v;
}

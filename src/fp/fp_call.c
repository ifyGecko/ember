/*
 * fp_call.c - The core's direct entry points for the F profile (src/include/uam/fp_call.h):
 * one per op, format and variant, plain integers in and out, the hart's flag words updated.
 * Integer arithmetic only, like the rest of the core.
 */
#include "uam/fp.h"

#include "../include/uam/fp_call.h"

/* The context of one op: the hart's architecture and the fields of env (UAM_F_ENV). */
static inline uam_fp_ctx ctx_of(const uam_cpu_fp *h, uint32_t env)
{
    uam_fp_ctx c = uam_fp_ctx_make(h->arch, env & 7u);
    c.ftz = (uint8_t)(env >> 3 & 3u);
    c.daz = (uint8_t)(env >> 5 & 1u);
    c.wrap = (uint8_t)(env >> 6 & 3u);
    return c;
}

/* The op's flags into the hart's words. */
static inline void done(uam_cpu_fp *h, const uam_fp_ctx *c, bool report)
{
    h->acc |= c->flags;
    if (report)
        h->last = c->flags | UAM_FP_LAST_SET;
}

static inline uam_fpv val(uam_fp_fmt f, uint64_t bits)
{
    return f == UAM_FP_B32 ? uam_fp_b32((uint32_t)bits) : uam_fp_b64(bits);
}

#define ARGS uam_cpu_fp *h, uint32_t env, uint64_t a, uint64_t b, uint64_t c, uint32_t aux
#define UNUSED_ARGS (void)a; (void)b; (void)c; (void)aux; (void)env

/* ---- a op b, sqrt a, fma: rf the result's format, f the operands' ----------------- */

#define BINARY(op, core, sfx, rf, f, rep)                                               \
    uint64_t uam_fpj_##op##sfx(ARGS)                                                   \
    {                                                                                  \
        UNUSED_ARGS;                                                                   \
        uam_fp_ctx x = ctx_of(h, env);                                                 \
        const uint64_t r = core(&x, rf, f, val(f, a), val(f, b)).m;                    \
        done(h, &x, rep);                                                              \
        return r;                                                                      \
    }
#define SQRT(sfx, rf, f, rep)                                                           \
    uint64_t uam_fpj_sqrt##sfx(ARGS)                                                   \
    {                                                                                  \
        UNUSED_ARGS;                                                                   \
        uam_fp_ctx x = ctx_of(h, env);                                                 \
        const uint64_t r = uam_fp_sqrt(&x, rf, f, val(f, a)).m;                        \
        done(h, &x, rep);                                                              \
        return r;                                                                      \
    }
#define FMA(sfx, rf, f, rep)                                                            \
    uint64_t uam_fpj_fma##sfx(ARGS)                                                    \
    {                                                                                  \
        UNUSED_ARGS;                                                                   \
        uam_fp_ctx x = ctx_of(h, env);                                                 \
        const uint64_t r = uam_fp_fma(&x, rf, f, val(f, a), val(f, b), val(f, c),      \
                                      aux >> UAM_F_FMA_SHIFT & 0xFu).m;                \
        done(h, &x, rep);                                                              \
        return r;                                                                      \
    }

#define B32 UAM_FP_B32
#define B64 UAM_FP_B64

#define ROUNDED(def, ...)                                                               \
    def(__VA_ARGS__, 32, B32, B32, false) def(__VA_ARGS__, 32_r, B32, B32, true)       \
    def(__VA_ARGS__, 64, B64, B64, false) def(__VA_ARGS__, 64_r, B64, B64, true)       \
    def(__VA_ARGS__, 64s, B32, B64, false) def(__VA_ARGS__, 64s_r, B32, B64, true)

ROUNDED(BINARY, add, uam_fp_add)
ROUNDED(BINARY, sub, uam_fp_sub)
ROUNDED(BINARY, mul, uam_fp_mul)
ROUNDED(BINARY, div, uam_fp_div)

/* the same without the operation's name in front */
#define ROUNDED1(def)                                                                   \
    def(32, B32, B32, false) def(32_r, B32, B32, true)                                 \
    def(64, B64, B64, false) def(64_r, B64, B64, true)                                 \
    def(64s, B32, B64, false) def(64s_r, B32, B64, true)

ROUNDED1(SQRT)
ROUNDED1(FMA)

/* ---- between formats -------------------------------------------------------------- */

#define CVT(sfx, rf, f, rep)                                                            \
    uint64_t uam_fpj_cvt##sfx(ARGS)                                                    \
    {                                                                                  \
        UNUSED_ARGS;                                                                   \
        uam_fp_ctx x = ctx_of(h, env);                                                 \
        const uint64_t r = uam_fp_convert(&x, rf, f, val(f, a)).m;                     \
        done(h, &x, rep);                                                              \
        return r;                                                                      \
    }
CVT(32, B64, B32, false)
CVT(32_r, B64, B32, true)
CVT(64, B32, B64, false)
CVT(64_r, B32, B64, true)

uint64_t uam_fpj_widen32(ARGS)
{
    UNUSED_ARGS;
    (void)h;
    return uam_fp_widen(B64, B32, val(B32, a)).m;
}

/* ---- to and from integers ----------------------------------------------------------- */

#define TOI(sfx, f, rep)                                                                \
    uint64_t uam_fpj_toi##sfx(ARGS)                                                    \
    {                                                                                  \
        UNUSED_ARGS;                                                                   \
        uam_fp_ctx x = ctx_of(h, env);                                                 \
        const unsigned bits = (aux & UAM_F_I64) ? 64 : 32;                             \
        uint64_t r = uam_fp_to_int(&x, f, val(f, a), bits, (aux & UAM_F_SIGNED) != 0,  \
                                   (aux & UAM_F_TRUNC) ? (uint8_t)UAM_FP_RTZ : x.rm,   \
                                   uam_f_scale(aux));                                  \
        if ((aux & UAM_F_INVCONST) && (x.flags & UAM_FP_INVALID))                      \
            r = b;                                                                     \
        done(h, &x, rep);                                                              \
        return bits == 64 ? r : r & 0xFFFFFFFFu;                                       \
    }
TOI(32, B32, false)
TOI(32_r, B32, true)
TOI(64, B64, false)
TOI(64_r, B64, true)

#define FROMI(sfx, rf, rep)                                                             \
    uint64_t uam_fpj_fromi##sfx(ARGS)                                                  \
    {                                                                                  \
        UNUSED_ARGS;                                                                   \
        uam_fp_ctx x = ctx_of(h, env);                                                 \
        const uint64_t r = uam_fp_from_int(&x, rf, a, (aux & UAM_F_I64) ? 64 : 32,     \
                                           (aux & UAM_F_SIGNED) != 0,                  \
                                           uam_f_scale(aux)).m;                        \
        done(h, &x, rep);                                                              \
        return r;                                                                      \
    }
FROMI(32, B32, false)
FROMI(32_r, B32, true)
FROMI(64, B64, false)
FROMI(64_r, B64, true)

/* ---- compare, class ------------------------------------------------------------------ */

#define CMP(sfx, f, rep)                                                                \
    uint64_t uam_fpj_cmp##sfx(ARGS)                                                    \
    {                                                                                  \
        UNUSED_ARGS;                                                                   \
        uam_fp_ctx x = ctx_of(h, env);                                                 \
        const int r = uam_fp_compare(&x, f, val(f, a), val(f, b),                      \
                                     (aux & UAM_F_SIGNALLING) != 0);                   \
        done(h, &x, rep);                                                              \
        return (uint64_t)r;                                                            \
    }
CMP(32, B32, false)
CMP(32_r, B32, true)
CMP(64, B64, false)
CMP(64_r, B64, true)

uint64_t uam_fpj_class32(ARGS)
{
    UNUSED_ARGS;
    return uam_fp_class(h->arch, B32, val(B32, a));
}

uint64_t uam_fpj_class64(ARGS)
{
    UNUSED_ARGS;
    return uam_fp_class(h->arch, B64, val(B64, a));
}

/* ---- the entry point of an op ------------------------------------------------------- */

/* fn[w64][rf32][report] of an op rounded like FADD */
#define TABLE(op)                                                                        \
    static const uam_fpj_fn op##_fns[2][2][2] = {                                        \
        { { uam_fpj_##op##32, uam_fpj_##op##32_r }, { NULL, NULL } },                    \
        { { uam_fpj_##op##64, uam_fpj_##op##64_r }, { uam_fpj_##op##64s, uam_fpj_##op##64s_r } },\
    };
TABLE(add)
TABLE(sub)
TABLE(mul)
TABLE(div)
TABLE(sqrt)
TABLE(fma)

uam_fpj_fn uam_fpj_entry(uam_opcode op, unsigned w, uint32_t aux)
{
    const unsigned wi = w == 64, r = (aux & UAM_F_REPORT) != 0, s = (aux & UAM_F_RF32) != 0;
    switch (op) {
    case UAM_OP_FADD:   return add_fns[wi][s][r];
    case UAM_OP_FSUB:   return sub_fns[wi][s][r];
    case UAM_OP_FMUL:   return mul_fns[wi][s][r];
    case UAM_OP_FDIV:   return div_fns[wi][s][r];
    case UAM_OP_FSQRT:  return sqrt_fns[wi][s][r];
    case UAM_OP_FMA:    return fma_fns[wi][s][r];
    case UAM_OP_FCVT:
        if (aux & UAM_F_EXACT)
            return wi ? NULL : uam_fpj_widen32;
        return wi ? (r ? uam_fpj_cvt64_r : uam_fpj_cvt64) : (r ? uam_fpj_cvt32_r : uam_fpj_cvt32);
    case UAM_OP_FTOI:   return wi ? (r ? uam_fpj_toi64_r : uam_fpj_toi64)
                                  : (r ? uam_fpj_toi32_r : uam_fpj_toi32);
    case UAM_OP_FFROMI: return wi ? (r ? uam_fpj_fromi64_r : uam_fpj_fromi64)
                                  : (r ? uam_fpj_fromi32_r : uam_fpj_fromi32);
    case UAM_OP_FCMP:   return wi ? (r ? uam_fpj_cmp64_r : uam_fpj_cmp64)
                                  : (r ? uam_fpj_cmp32_r : uam_fpj_cmp32);
    case UAM_OP_FCLASS: return wi ? uam_fpj_class64 : uam_fpj_class32;
    default:            return NULL;
    }
}

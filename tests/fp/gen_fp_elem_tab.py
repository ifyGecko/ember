#!/usr/bin/env python3
"""gen_fp_elem_tab.py OUT | --check FILE - the constants of the software float core's
elementary functions (src/fp/fp_elem.c), written as src/fp/fp_elem_tab.h.

Every constant is computed here from its definition in Python integers (fixed point at
WORK bits, then rounded to nearest at the width the C code reads): pi by Machin's formula,
ln 2 from the series of atanh(1/3), the other logarithms from atanh series of exact
rationals, powers of two and the sines and cosines from their Taylor series, arctangents
from their Taylor series after two argument halvings (atan x = 2 atan(x / (1 + sqrt(1 +
x^2))), the square root by math.isqrt). The series coefficients are exact rationals
rounded once. No binary floating point of the host is used. Each value is computed at two
working precisions and must agree, so a rounding that the working precision could not
decide stops the script.

--check FILE: compute the header and compare it with FILE (a meson test); exit 1 if they
differ.

Fixed-point names in the header: Q0.128 is a uam_fpi_u128 v standing for v / 2^128 (a
value in [0, 1)), Q1.127 for v / 2^127 (a value in [0, 2)).
"""
import math
import sys

WORK = 448          # working bits; the check runs again at WORK + 64


def machin_pi(W):
    """pi * 2^W, within a few units."""
    def atan_inv(n):
        s, t, k, n2 = 0, (1 << (W + 16)) // n, 0, n * n
        while t:
            s += t // (2 * k + 1) if k % 2 == 0 else -(t // (2 * k + 1))
            t //= n2
            k += 1
        return s
    return (4 * (4 * atan_inv(5) - atan_inv(239))) >> 16


def atanh_ratio(p, q, W):
    """atanh(p / q) * 2^W for |p / q| small (odd: computed on |p|)."""
    if p < 0:
        return -atanh_ratio(-p, q, W)
    x = (p << (W + 16)) // q
    x2 = (x * x) >> (W + 16)
    s, t, k = 0, x, 0
    while t:
        s += t // (2 * k + 1)
        t = (t * x2) >> (W + 16)
        k += 1
    return s >> 16


def ln_ratio(p, q, W):
    """ln(p / q) * 2^W (p, q > 0): 2 atanh((p - q) / (p + q))."""
    return 2 * atanh_ratio(p - q, p + q, W)


def exp_fix(a, W):
    """e^(a / 2^W) * 2^W for 0 <= a / 2^W < 1."""
    s, t, n = 0, 1 << W, 0
    while t:
        s += t
        n += 1
        t = (t * a >> W) // n
    return s


def sin_cos_fix(a, W):
    """(sin, cos) of a / 2^W (|a / 2^W| <= 1), times 2^W."""
    s, c = 0, 0
    t, n = 1 << W, 0                       # a^n / n!
    while t:
        if n % 4 == 0:
            c += t
        elif n % 4 == 1:
            s += t
        elif n % 4 == 2:
            c -= t
        else:
            s -= t
        n += 1
        t = (t * a >> W) // n
    return s, c


def atan_fix(x, W):
    """atan(x / 2^W) * 2^W for 0 <= x / 2^W <= 1: two halvings, then the Taylor series."""
    one = 1 << W
    for _ in range(2):
        r = math.isqrt(one * one + x * x)          # sqrt(1 + x^2) * 2^W
        x = (x << W) // (one + r)
    x2 = x * x >> W
    s, t, k = 0, x, 0
    while t:
        s += t // (2 * k + 1) if k % 2 == 0 else -(t // (2 * k + 1))
        t = t * x2 >> W
        k += 1
    return 4 * s


def rnd(v, W, bits):
    """v / 2^W rounded to nearest at `bits` fraction bits: an integer."""
    sh = W - bits
    return (v + (1 << (sh - 1))) >> sh


def constants(W):
    """Every constant as integers (fixed point as each entry says)."""
    pi = machin_pi(W)
    ln2 = ln_ratio(2, 1, W)
    c = {}
    c['PIO2'] = rnd(pi >> 1, W, 127)                  # Q1.127
    c['TWO_OVER_PI'] = rnd((1 << (2 * W)) // pi * 2, W, 256)   # 2/pi at 256 fraction bits
    c['LN2'] = rnd(ln2, W, 128)                       # Q0.128
    c['INV_LN2'] = rnd((1 << (2 * W)) // ln2, W, 127)  # Q1.127
    # log: r_j = round(2^32 / j) / 2^24 for j = 192..384 (the reciprocal of j / 256 to 24
    # bits), and |log2 r_j| in Q0.128
    c['LOG_R'] = [(2 ** 33 // j + 1) // 2 for j in range(192, 385)]
    lt = []
    for R in c['LOG_R']:
        v = ln_ratio(R, 1 << 24, W)
        lt.append(rnd(abs(v) * (1 << W) // ln2, W, 128))
    c['LOG_T'] = lt
    # 2^(i/64), i = 0..63, Q1.127
    c['EXP2_T'] = [rnd(exp_fix(i * ln2 // 64, W), W, 127) for i in range(64)]
    # atan(j/64), j = 0..64, Q0.128
    c['ATAN_T'] = [rnd(atan_fix((j << W) // 64, W), W, 128) for j in range(65)]
    # sin and cos of j * pi / 128, j = 0..32, Q0.128 (j = 0's cosine is not used)
    sc = [sin_cos_fix(j * pi // 128, W) for j in range(33)]
    c['SIN_T'] = [rnd(s, W, 128) for s, _ in sc]
    c['COS_T'] = [min(rnd(k, W, 128), (1 << 128) - 1) for _, k in sc]
    # series coefficients, Q0.128
    c['LOG_Q'] = [rnd((1 << W) // k, W, 128) for k in range(2, 17)]               # 1/2 .. 1/16
    c['EXP_Q'] = [rnd((1 << W) // math.factorial(k), W, 128) for k in range(2, 15)]  # 1/2! .. 1/14!
    c['ATAN_Q'] = [rnd((1 << W) // (2 * k + 1), W, 128) for k in range(1, 11)]     # 1/3 .. 1/21
    c['SIN_Q'] = [rnd((1 << W) // math.factorial(2 * k + 1), W, 128) for k in range(1, 9)]  # 1/3! ..
    c['COS_Q'] = [rnd((1 << W) // math.factorial(2 * k), W, 128) for k in range(1, 9)]      # 1/2! ..
    return c


def u128(v):
    assert 0 <= v < 1 << 128, hex(v)
    return '{ UINT64_C(0x%016X), UINT64_C(0x%016X) }' % (v >> 64, v & ((1 << 64) - 1))


def table(name, what, vals):
    lines = ['/* %s */' % what, 'static const uam_fpi_u128 %s[%d] = {' % (name, len(vals))]
    lines += ['    %s,' % u128(v) for v in vals]
    lines.append('};')
    return lines


def header():
    a, b = constants(WORK), constants(WORK + 64)
    if a != b:
        sys.stderr.write('gen_fp_elem_tab: the working precision cannot decide a rounding\n')
        sys.exit(1)
    c = a
    t = c['TWO_OVER_PI']
    words = [(t >> (64 * k)) & ((1 << 64) - 1) for k in (3, 2, 1, 0)]
    out = [
        '/*',
        ' * fp_elem_tab.h - The constants of the elementary functions (fp_elem.c). Generated by',
        ' * tests/fp/gen_fp_elem_tab.py, which computes each from its definition in exact',
        ' * integer arithmetic and rounds it to nearest; do not edit (a test compares this file',
        ' * with what the script writes). Q0.128: v / 2^128; Q1.127: v / 2^127.',
        ' */',
        '#ifndef UAM_FP_ELEM_TAB_H',
        '#define UAM_FP_ELEM_TAB_H',
        '',
        '/* pi/2, Q1.127 */',
        'static const uam_fpi_u128 ELEM_PIO2 = %s;' % u128(c['PIO2']),
        '/* ln 2, Q0.128 */',
        'static const uam_fpi_u128 ELEM_LN2 = %s;' % u128(c['LN2']),
        '/* 1 / ln 2, Q1.127 */',
        'static const uam_fpi_u128 ELEM_INV_LN2 = %s;' % u128(c['INV_LN2']),
        '/* 2/pi to 256 fraction bits, the most significant word first */',
        'static const uint64_t ELEM_TWO_OVER_PI[4] = {',
        '    %s,' % ', '.join('UINT64_C(0x%016X)' % w for w in words[:2]),
        '    %s,' % ', '.join('UINT64_C(0x%016X)' % w for w in words[2:]),
        '};',
        '/* log2: r_j = round(2^32 / j) / 2^24, the reciprocal of j / 256 for j = 192..384, as the',
        ' * integer round(2^32 / j) */',
        'static const uint32_t ELEM_LOG_R[%d] = {' % len(c['LOG_R']),
    ]
    rs = c['LOG_R']
    for k in range(0, len(rs), 6):
        out.append('    ' + ' '.join('%du,' % r for r in rs[k:k + 6]))
    out.append('};')
    out += table('ELEM_LOG_T', '|log2 r_j|, Q0.128 (log2 r_j < 0 for j > 256)', c['LOG_T'])
    out += table('ELEM_EXP2_T', '2^(i/64), i = 0..63, Q1.127', c['EXP2_T'])
    out += table('ELEM_ATAN_T', 'atan(j/64), j = 0..64, Q0.128', c['ATAN_T'])
    out += table('ELEM_SIN_T', 'sin(j pi/128), j = 0..32, Q0.128', c['SIN_T'])
    out += table('ELEM_COS_T', 'cos(j pi/128), j = 0..32, Q0.128 (entry 0 saturated: not used)',
                 c['COS_T'])
    out += table('ELEM_LOG_Q', '1/k, k = 2..16: ln(1+t) = t (1 - t/2 + t^2/3 - ...)', c['LOG_Q'])
    out += table('ELEM_EXP_Q', '1/k!, k = 2..14: e^w - 1 = w (1 + w/2! + w^2/3! + ...)', c['EXP_Q'])
    out += table('ELEM_ATAN_Q', '1/(2k+1), k = 1..10: atan d = d (1 - d^2/3 + d^4/5 - ...)',
                 c['ATAN_Q'])
    out += table('ELEM_SIN_Q', '1/(2k+1)!, k = 1..8: sin d = d (1 - d^2/3! + d^4/5! - ...)',
                 c['SIN_Q'])
    out += table('ELEM_COS_Q', '1/(2k)!, k = 1..8: cos d = 1 - d^2/2! + d^4/4! - ...', c['COS_Q'])
    out += ['', '#endif /* UAM_FP_ELEM_TAB_H */', '']
    return '\n'.join(out)


def main():
    if len(sys.argv) == 3 and sys.argv[1] == '--check':
        with open(sys.argv[2]) as f:
            have = f.read()
        if have != header():
            sys.stderr.write('gen_fp_elem_tab: %s is not what the script writes\n' % sys.argv[2])
            return 1
        print('gen_fp_elem_tab: %s up to date' % sys.argv[2])
        return 0
    if len(sys.argv) != 2:
        sys.stderr.write('usage: gen_fp_elem_tab.py OUT | --check FILE\n')
        return 2
    with open(sys.argv[1], 'w') as f:
        f.write(header())
    return 0


if __name__ == '__main__':
    sys.exit(main())

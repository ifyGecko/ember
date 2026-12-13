#!/usr/bin/env python3
"""pi_distance.py - How close an 80-bit number below 2^63 comes to a multiple of pi/2.

src/fp/fp_elem.c reduces the argument of tan, sin and cos with 2/pi to 256 bits. The
reduced argument keeps enough good bits only if no operand lies too close to a multiple of
pi/2; this script finds how close the closest one comes, from first principles.

An operand of exponent e is x = M 2^(e-63), 2^63 <= M < 2^64, and x / (pi/2) = M a with
a = 2^(e-62) / pi. Its distance from the nearest multiple of pi/2, in units of pi/2, is
||M a||, the distance of M a from the nearest integer. Over all M < 2^64 that is smallest
at a denominator of a convergent of a's continued fraction (the best-approximation
property), so the convergents below 2^64 bound it from below for every operand of that
exponent. Below e = -1 nothing is reduced (|x| < pi/2 needs no quadrant; fp_elem.c reduces
only from 2^-7 up, and there |x| < pi/4 gives k = 0 exactly).

Prints, per exponent, log2 of the smallest distance (units of pi/2), and the worst.
Integer and rational arithmetic only.

    python3 tests/fp/pi_distance.py
"""
import math
from fractions import Fraction

W = 1200                    # bits of pi: far more than any convergent below 2^64 needs


def atan_inv(n, w):
    """atan(1/n) * 2^w, truncated (error below the number of terms)."""
    s, t, k, n2 = 0, (1 << w) // n, 0, n * n
    while t:
        s += t // (2 * k + 1) if k % 2 == 0 else -(t // (2 * k + 1))
        t //= n2
        k += 1
    return s


def main():
    pi = 4 * (4 * atan_inv(5, W + 16) - atan_inv(239, W + 16)) >> 16     # pi * 2^W
    worst = None
    for e in range(-1, 63):
        a = Fraction(1 << W, pi) * Fraction(2) ** (e - 62)
        h0, h1, k0, k1 = 0, 1, 1, 0
        x, best = a, None
        while True:
            q = x.numerator // x.denominator
            h0, h1 = h1, q * h1 + h0
            k0, k1 = k1, q * k1 + k0
            if k1 >= 1 << 64:
                break
            d = abs(k1 * a - h1)
            if d and (best is None or d < best):
                best = d
            f = x - q
            if f == 0:
                break
            x = 1 / f
        lg = math.log2(best.numerator) - math.log2(best.denominator)
        print('e %3d: log2 min distance %.2f' % (e, lg))
        if worst is None or lg < worst[0]:
            worst = (lg, e)
    print('worst: 2^%.2f (units of pi/2) at e = %d' % worst)


if __name__ == '__main__':
    main()

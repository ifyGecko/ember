#!/usr/bin/env python3
"""gen_fp_vectors.py OUT - the software float core's test vectors (tests/unit/test_fp.c).

Every expected result is computed from IEEE 754's definitions on exact values: an operand
is decoded to its exact value (an integer times a power of two); sums, products and fused
sums are exact integers times powers of two, a quotient an exact rational, a square root
is located between integers with math.isqrt and compared exactly; the exact result is then
rounded by the definition of rounding (the two representable neighbours of the target's
precision and exponent range around it, chosen by the mode), with tininess by either rule,
overflow, the exponent-wrapped results, the two flush rules and each architecture's NaN
rules as uam/fp.h states them. No binary floating point of the host is used anywhere
(Python's float type never appears), and nothing here shares an algorithm with the C core
(no sticky bits, no fixed-width windows).

Output: one text file. '#' lines are comments; the first line is `# fp vectors 1 COUNT`;
then one case per line:

    OP RF F ARCH RM PREC FTZ DAZ WRAP ARG0 ARG1 A B D -> R FLAGS X0 X1

OP the operation; RF and F the result's and the operands' formats (b32 b64 x80); ARCH the
parameter set; RM the rounding mode (rne rtz rup rdn rmm); PREC FTZ DAZ WRAP the context
in decimal; ARG0 ARG1 the operation's extra arguments as 64-bit two's-complement hex;
A B D the operands as 20 hex digits each (the 16-bit sign/exponent word, then the 64-bit
word); R the result in the same form (an integer result, a compare's or a class's number
in the low word); FLAGS the whole flag word (8 hex digits); X0 X1 a remainder's quotient
bits and partial flag (0 otherwise).
"""
import math
import random
import sys
import time

# ---- the flag word and the parameters (uam/fp.h) --------------------------------------

INVALID, DIVZERO, OVERFLOW, UNDERFLOW, INEXACT = 1, 2, 4, 8, 16
TINY, ROUNDED_UP, DENORMAL = 32, 64, 128
INV_SNAN, INV_ISI, INV_IMZ, INV_ZDZ = 1 << 8, 1 << 9, 1 << 10, 1 << 11
INV_IDI, INV_SQRT, INV_CVI, INV_CMP = 1 << 12, 1 << 13, 1 << 14, 1 << 15
INV_UNSUP, INV_REM = 1 << 16, 1 << 17

RNE, RTZ, RUP, RDN, RMM = range(5)
RM_NAMES = ['rne', 'rtz', 'rup', 'rdn', 'rmm']

FTZ_OFF, FTZ_TINY, FTZ_SUBNORMAL = 0, 1, 2
WRAP_OVERFLOW, WRAP_UNDERFLOW = 1, 2

NEG_PRODUCT, NEG_ADDEND, NEG_RESULT, ORDER_ADB = 1, 2, 4, 8
REM_NEAREST, REM_TRUNC = 0, 1
LT, EQ, GT, UN = 0, 1, 2, 3
C_ZERO, C_SUBNORMAL, C_NORMAL, C_INF, C_QNAN, C_SNAN, C_UNSUPPORTED = 1, 2, 3, 4, 5, 6, 7
C_NEG = 0x10


class Fmt:
    def __init__(self, name, P, ebits, wrap):
        self.name, self.P, self.ebits, self.wrap = name, P, ebits, wrap
        self.bias = (1 << (ebits - 1)) - 1
        self.emax = self.bias
        self.emin = 1 - self.bias


B32 = Fmt('b32', 24, 8, 192)
B64 = Fmt('b64', 53, 11, 1536)
X80 = Fmt('x80', 64, 15, 24576)
FMTS = {'b32': B32, 'b64': B64, 'x80': X80}


class Arch:
    def __init__(self, name, nan, snan, tiny, imz, dnan):
        self.name, self.nan, self.snan, self.tiny, self.imz = name, nan, snan, tiny, imz
        self.dnan = dnan        # format name -> (se, m)


ARCHS = {
    'mips': Arch('mips', 'default', 'legacy', 'before', 0,
                 {'b32': (0, 0x7FBFFFFF), 'b64': (0, 0x7FF7FFFFFFFFFFFF),
                  'x80': (0x7FFF, 0xBFFFFFFFFFFFFFFF)}),
    'ppc': Arch('ppc', 'first', 'ieee', 'before', 1,
                {'b32': (0, 0x7FC00000), 'b64': (0, 0x7FF8000000000000),
                 'x80': (0x7FFF, 0xC000000000000000)}),
    'xtensa': Arch('xtensa', 'default', 'none', 'before', 0,
                   {'b32': (0, 0x7FC00000), 'b64': (0, 0x7FF8000000000000),
                    'x80': (0x7FFF, 0xC000000000000000)}),
    'sse': Arch('sse', 'first', 'ieee', 'after', 0,
                {'b32': (0, 0xFFC00000), 'b64': (0, 0xFFF8000000000000),
                 'x80': (0xFFFF, 0xC000000000000000)}),
    'x87': Arch('x87', 'x87', 'ieee', 'after', 0,
                {'b32': (0, 0xFFC00000), 'b64': (0, 0xFFF8000000000000),
                 'x80': (0xFFFF, 0xC000000000000000)}),
}

M64 = (1 << 64) - 1

# ---- exact values ----------------------------------------------------------------------


class Dy:
    """A nonzero dyadic magnitude n * 2^e (n > 0)."""
    __slots__ = ('n', 'e')

    def __init__(self, n, e):
        self.n, self.e = n, e

    def ilog2(self):
        return self.e + self.n.bit_length() - 1

    def scaled(self, k):
        return Dy(self.n, self.e + k)

    def split(self, L):
        """(floor(x / 2^L), exact, the fraction compared with 1/2: -1, 0, 1)."""
        t = self.e - L
        if t >= 0:
            return self.n << t, True, -1
        q, r = divmod(self.n, 1 << -t)
        if r == 0:
            return q, True, -1
        half = 1 << (-t - 1)
        return q, False, (r > half) - (r < half)


class Rat:
    """A positive rational num / den * 2^e."""
    __slots__ = ('num', 'den', 'e')

    def __init__(self, num, den, e):
        self.num, self.den, self.e = num, den, e

    def ilog2(self):
        d = self.num.bit_length() - self.den.bit_length()
        if d >= 0:
            ok = self.num >= self.den << d
        else:
            ok = self.num << -d >= self.den
        return self.e + (d if ok else d - 1)

    def scaled(self, k):
        return Rat(self.num, self.den, self.e + k)

    def split(self, L):
        t = self.e - L
        N, D = (self.num << t, self.den) if t >= 0 else (self.num, self.den << -t)
        q, r = divmod(N, D)
        if r == 0:
            return q, True, -1
        return q, False, (2 * r > D) - (2 * r < D)


class Sqrt:
    """The square root of a positive Dy."""
    __slots__ = ('x',)

    def __init__(self, x):
        self.x = x

    def ilog2(self):
        return self.x.ilog2() // 2

    def scaled(self, k):
        return Sqrt(self.x.scaled(2 * k))

    def split(self, L):
        # sqrt(x) / 2^L = sqrt(x / 2^(2L)) = sqrt(N / D)
        t = self.x.e - 2 * L
        N, D = (self.x.n << t, 1) if t >= 0 else (self.x.n, 1 << -t)
        q = math.isqrt(N // D)
        if q * q * D == N:
            return q, True, -1
        # compare sqrt(N/D) with q + 1/2: 4N against (2q + 1)^2 D
        lhs, rhs = 4 * N, (2 * q + 1) * (2 * q + 1) * D
        return q, False, (lhs > rhs) - (lhs < rhs)


# ---- encodings ------------------------------------------------------------------------


def frac_bits(F):
    return F.P - 1


def zero(F, neg):
    if F is X80:
        return (0x8000 if neg else 0, 0)
    return (0, (1 << (frac_bits(F) + F.ebits)) if neg else 0)


def inf(F, neg):
    if F is X80:
        return ((0x8000 if neg else 0) | 0x7FFF, 1 << 63)
    s = (1 << (frac_bits(F) + F.ebits)) if neg else 0
    return (0, s | (((1 << F.ebits) - 1) << frac_bits(F)))


def encode(F, neg, n, L):
    """The value n * 2^L (n > 0), representable in F, as F's bits."""
    while not n & 1:
        n >>= 1
        L += 1
    e = L + n.bit_length() - 1
    if e < F.emin:
        m, field = n << (L - (F.emin - (F.P - 1))), 0
    else:
        m, field = n << (L - (e - (F.P - 1))), e + F.bias
    assert m < (1 << F.P) and field < (1 << F.ebits) - 1
    if F is X80:
        return ((0x8000 if neg else 0) | field, m)
    fb = frac_bits(F)
    return (0, (int(neg) << (fb + F.ebits)) | (field << fb) | (m & ((1 << fb) - 1)))


def clean(F, v):
    se, m = v
    if F is X80:
        return v
    if F is B32:
        return (0, m & 0xFFFFFFFF)
    return (0, m)


class Val:
    __slots__ = ('kind', 'neg', 'snan', 'mag', 'sub', 'bits', 'fmt')


def decode(F, v, arch):
    """An operand's kind ('zero', 'fin', 'inf', 'nan', 'unsup'), sign, exact magnitude,
    whether it is subnormal (a pseudo-denormal too) and, for a NaN, whether it signals
    under the architecture's convention."""
    se, m = clean(F, v)
    x = Val()
    x.bits, x.fmt, x.snan, x.sub, x.mag = (se, m), F, False, False, None
    if F is X80:
        e, ibit = se & 0x7FFF, m >> 63
        x.neg = bool(se >> 15)
        if e == 0x7FFF:
            if not ibit:
                x.kind = 'unsup'
                return x
            if (m & ((1 << 63) - 1)) == 0:
                x.kind = 'inf'
                return x
            x.kind, quiet = 'nan', (m >> 62) & 1
        elif e == 0:
            if m == 0:
                x.kind = 'zero'
                return x
            x.kind, x.sub, x.mag = 'fin', True, Dy(m, 1 - X80.bias - 63)
            return x
        else:
            if not ibit:
                x.kind = 'unsup'
                return x
            x.kind, x.mag = 'fin', Dy(m, e - X80.bias - 63)
            return x
    else:
        fb = frac_bits(F)
        frac, e = m & ((1 << fb) - 1), (m >> fb) & ((1 << F.ebits) - 1)
        x.neg = bool(m >> (fb + F.ebits))
        if e == (1 << F.ebits) - 1:
            if frac == 0:
                x.kind = 'inf'
                return x
            x.kind, quiet = 'nan', (frac >> (fb - 1)) & 1
        elif e == 0:
            if frac == 0:
                x.kind = 'zero'
                return x
            x.kind, x.sub, x.mag = 'fin', True, Dy(frac, F.emin - fb)
            return x
        else:
            x.kind, x.mag = 'fin', Dy(frac | (1 << fb), e - F.bias - fb)
            return x
    if arch is not None:
        x.snan = {'ieee': not quiet, 'legacy': bool(quiet), 'none': False}[arch.snan]
    return x


class Ctx:
    def __init__(self, arch, rm, prec=0, ftz=0, daz=0, wrap=0):
        self.arch, self.rm, self.prec, self.ftz, self.daz, self.wrap = arch, rm, prec, ftz, daz, wrap
        self.flags = 0

    def read(self, F, v):
        x = decode(F, v, self.arch)
        if x.sub:
            self.flags |= DENORMAL
            if self.daz:
                x.kind, x.mag = 'zero', None
        return x


# ---- NaNs ------------------------------------------------------------------------------


def nan_left(x):
    """A NaN's fraction field, left-aligned in 64 bits (the quiet bit at bit 63)."""
    se, m = x.bits
    if x.fmt is X80:
        return (m << 1) & M64
    fb = frac_bits(x.fmt)
    return (m & ((1 << fb) - 1)) << (64 - fb)


def nan_pack(F, neg, left):
    if F is X80:
        return ((0x8000 if neg else 0) | 0x7FFF, (1 << 63) | (left >> 1))
    fb = frac_bits(F)
    return inf(F, neg)[0], inf(F, neg)[1] | (left >> (64 - fb))


def nan_result(c, rf, ops):
    """B.2: INVALID|INV_SNAN for a signalling operand; the rule's NaN, quieted."""
    nans = [x for x in ops if x.kind == 'nan']
    if any(x.snan for x in nans):
        c.flags |= INVALID | INV_SNAN
    a = c.arch
    if a.nan == 'default':
        return a.dnan[rf.name]
    pick = nans[0]
    if a.nan == 'x87':
        for x in nans[1:]:
            if pick.snan != x.snan:
                if pick.snan:
                    pick = x
                continue
            if nan_left(x) > nan_left(pick) or (nan_left(x) == nan_left(pick) and pick.neg and not x.neg):
                pick = x
    if a.snan == 'legacy':
        return a.dnan[rf.name]
    return nan_pack(rf, pick.neg, nan_left(pick) | (1 << 63))


def invalid(c, rf, cause):
    c.flags |= INVALID | cause
    return c.arch.dnan[rf.name]


# ---- rounding, by definition -----------------------------------------------------------


def step(x, L, rm, neg):
    """x rounded to a multiple of 2^L by the mode: (n, inexact, magnitude increased)."""
    n, exact, half = x.split(L)
    if exact:
        return n, False, False
    if rm == RNE:
        inc = half > 0 or (half == 0 and n & 1)
    elif rm == RMM:
        inc = half >= 0
    elif rm == RUP:
        inc = not neg
    elif rm == RDN:
        inc = neg
    else:
        inc = False
    return n + inc, True, bool(inc)


def below(n, L, e):
    """n * 2^L < 2^e."""
    return L < e and n < (1 << (e - L))


def round_real(c, F, p, neg, x):
    """A nonzero exact magnitude x with sign neg, rounded to p bits in F's range."""
    e = x.ilog2()
    if e >= F.emin:
        tiny = False
    elif c.arch.tiny == 'before':
        tiny = True
    else:
        L1 = e - p + 1
        n1, _, _ = step(x, L1, c.rm, neg)
        tiny = below(n1, L1, F.emin)
    if tiny and c.wrap & WRAP_UNDERFLOW:
        sub = Ctx(c.arch, c.rm)
        r = round_real(sub, F, p, neg, x.scaled(F.wrap))
        c.flags |= sub.flags | TINY | (UNDERFLOW if sub.flags & INEXACT else 0)
        return r
    if tiny and c.ftz == FTZ_TINY:
        c.flags |= TINY | UNDERFLOW | INEXACT
        return zero(F, neg)
    L = max(e - p + 1, F.emin - (p - 1))       # a subnormal keeps the precision's last place
    n, inexact, up = step(x, L, c.rm, neg)
    if c.ftz == FTZ_SUBNORMAL and n and below(n, L, F.emin):
        c.flags |= TINY | UNDERFLOW | INEXACT
        return zero(F, neg)
    if n and not below(n, L, F.emax + 1):
        if c.wrap & WRAP_OVERFLOW:
            sub = Ctx(c.arch, c.rm)
            r = round_real(sub, F, p, neg, x.scaled(-F.wrap))
            c.flags |= sub.flags | OVERFLOW
            return r
        to_inf = c.rm in (RNE, RMM) or (c.rm == RUP and not neg) or (c.rm == RDN and neg)
        c.flags |= OVERFLOW | INEXACT | (ROUNDED_UP if to_inf else 0)
        if to_inf:
            return inf(F, neg)
        return encode(F, neg, (1 << p) - 1, F.emax - (p - 1))
    if inexact:
        c.flags |= INEXACT
    if up:
        c.flags |= ROUNDED_UP
    if tiny:
        c.flags |= TINY | (UNDERFLOW if inexact else 0)
    return encode(F, neg, n, L) if n else zero(F, neg)


def prec_of(c, rf):
    if rf is X80 and c.prec in (24, 53):
        return c.prec
    return rf.P


# ---- signed exact arithmetic (integers times powers of two) ------------------------------


def sval(x):
    """A finite or zero operand as (signed integer, exponent)."""
    if x.kind == 'zero':
        return 0, 0
    return (-x.mag.n if x.neg else x.mag.n), x.mag.e


def sadd(a, b):
    (na, ea), (nb, eb) = a, b
    if na == 0:
        return b
    if nb == 0:
        return a
    e = min(ea, eb)
    return (na << (ea - e)) + (nb << (eb - e)), e


def round_signed(c, F, p, s):
    n, e = s
    return round_real(c, F, p, n < 0, Dy(abs(n), e))


# ---- the operations ------------------------------------------------------------------


def op_addsub(c, rf, f, A, B, subtract):
    a, b = c.read(f, A), c.read(f, B)
    if 'unsup' in (a.kind, b.kind):
        return invalid(c, rf, INV_UNSUP)
    if 'nan' in (a.kind, b.kind):
        return nan_result(c, rf, [a, b])
    bneg = b.neg != subtract
    if a.kind == 'inf' and b.kind == 'inf':
        if a.neg != bneg:
            return invalid(c, rf, INV_ISI)
        return inf(rf, a.neg)
    if a.kind == 'inf':
        return inf(rf, a.neg)
    if b.kind == 'inf':
        return inf(rf, bneg)
    if a.kind == 'zero' and b.kind == 'zero':
        return zero(rf, a.neg) if a.neg == bneg else zero(rf, c.rm == RDN)
    sa = sval(a)
    sb = sval(b)
    if bneg != b.neg:
        sb = (-sb[0], sb[1])
    s = sadd(sa, sb)
    if s[0] == 0:
        return zero(rf, c.rm == RDN)
    return round_signed(c, rf, prec_of(c, rf), s)


def op_mul(c, rf, f, A, B):
    a, b = c.read(f, A), c.read(f, B)
    if 'unsup' in (a.kind, b.kind):
        return invalid(c, rf, INV_UNSUP)
    if 'nan' in (a.kind, b.kind):
        return nan_result(c, rf, [a, b])
    neg = a.neg != b.neg
    if {a.kind, b.kind} == {'inf', 'zero'}:
        return invalid(c, rf, INV_IMZ)
    if 'inf' in (a.kind, b.kind):
        return inf(rf, neg)
    if 'zero' in (a.kind, b.kind):
        return zero(rf, neg)
    return round_real(c, rf, prec_of(c, rf), neg, Dy(a.mag.n * b.mag.n, a.mag.e + b.mag.e))


def op_div(c, rf, f, A, B):
    a, b = c.read(f, A), c.read(f, B)
    if 'unsup' in (a.kind, b.kind):
        return invalid(c, rf, INV_UNSUP)
    if 'nan' in (a.kind, b.kind):
        return nan_result(c, rf, [a, b])
    neg = a.neg != b.neg
    if a.kind == 'inf' and b.kind == 'inf':
        return invalid(c, rf, INV_IDI)
    if a.kind == 'zero' and b.kind == 'zero':
        return invalid(c, rf, INV_ZDZ)
    if a.kind == 'inf':
        return inf(rf, neg)
    if b.kind == 'inf' or a.kind == 'zero':
        return zero(rf, neg)
    if b.kind == 'zero':
        c.flags |= DIVZERO
        return inf(rf, neg)
    return round_real(c, rf, prec_of(c, rf), neg, Rat(a.mag.n, b.mag.n, a.mag.e - b.mag.e))


def op_sqrt(c, rf, f, A):
    a = c.read(f, A)
    if a.kind == 'unsup':
        return invalid(c, rf, INV_UNSUP)
    if a.kind == 'nan':
        return nan_result(c, rf, [a])
    if a.kind == 'zero':
        return zero(rf, a.neg)
    if a.neg:
        return invalid(c, rf, INV_SQRT)
    if a.kind == 'inf':
        return inf(rf, False)
    return round_real(c, rf, prec_of(c, rf), False, Sqrt(a.mag))


def op_fma(c, rf, f, A, B, D, neg, scale):
    if f is X80:
        return invalid(c, rf, INV_UNSUP)
    a, b, d = c.read(f, A), c.read(f, B), c.read(f, D)
    imz = {a.kind, b.kind} == {'inf', 'zero'}
    if 'nan' in (a.kind, b.kind, d.kind):
        if c.arch.imz and a.kind != 'nan' and b.kind != 'nan' and d.kind == 'nan' and imz:
            c.flags |= INVALID | INV_IMZ
        return nan_result(c, rf, [a, d, b] if neg & ORDER_ADB else [a, b, d])
    if imz:
        return invalid(c, rf, INV_IMZ)
    pn = (a.neg != b.neg) != bool(neg & NEG_PRODUCT)
    dn = d.neg != bool(neg & NEG_ADDEND)
    pinf = 'inf' in (a.kind, b.kind)
    if pinf and d.kind == 'inf' and pn != dn:
        return invalid(c, rf, INV_ISI)
    if pinf:
        r = inf(rf, pn)
    elif d.kind == 'inf':
        r = inf(rf, dn)
    else:
        pzero = 'zero' in (a.kind, b.kind)
        if pzero and d.kind == 'zero':
            r = zero(rf, pn) if pn == dn else zero(rf, c.rm == RDN)
        else:
            sp = (0, 0) if pzero else ((-1 if pn else 1) * a.mag.n * b.mag.n, a.mag.e + b.mag.e)
            sd = (0, 0) if d.kind == 'zero' else ((-1 if dn else 1) * d.mag.n, d.mag.e)
            s = sadd(sp, sd)
            if s[0] == 0:
                r = zero(rf, c.rm == RDN)
            else:
                r = round_signed(c, rf, rf.P, (s[0], s[1] + scale))
    if neg & NEG_RESULT:
        r = negate(rf, r)
    return r


def negate(F, v):
    se, m = v
    if F is X80:
        return (se ^ 0x8000, m)
    return (0, m ^ (1 << (frac_bits(F) + F.ebits)))


def op_convert(c, rf, f, A):
    a = c.read(f, A)
    if a.kind == 'unsup':
        return invalid(c, rf, INV_UNSUP)
    if a.kind == 'nan':
        return nan_result(c, rf, [a])
    if a.kind == 'inf':
        return inf(rf, a.neg)
    if a.kind == 'zero':
        return zero(rf, a.neg)
    return round_real(c, rf, rf.P, a.neg, a.mag)


def op_widen(rf, f, A):
    a = decode(f, A, None)
    if rf is f:
        return clean(f, A)
    if a.kind == 'nan':
        return nan_pack(rf, a.neg, nan_left(a))
    if a.kind == 'inf':
        return inf(rf, a.neg)
    if a.kind == 'zero':
        return zero(rf, a.neg)
    n, e = a.mag.n, a.mag.e
    return encode(rf, a.neg, n, e)


def int_range(bits, signed):
    if signed:
        return -(1 << (bits - 1)), (1 << (bits - 1)) - 1
    return 0, (1 << bits) - 1


def op_toi(c, f, A, bits, signed, rm, scale):
    lo, hi = int_range(bits, signed)
    a = c.read(f, A)
    if a.kind == 'unsup':
        c.flags |= INVALID | INV_CVI | INV_UNSUP
        return hi & M64
    if a.kind == 'nan':
        c.flags |= INVALID | INV_CVI | (INV_SNAN if a.snan else 0)
        return hi & M64
    if a.kind == 'inf':
        c.flags |= INVALID | INV_CVI
        return (lo if a.neg else hi) & M64
    if a.kind == 'zero':
        return 0
    n, inexact, up = step(a.mag.scaled(scale), 0, rm, a.neg)
    v = -n if a.neg else n
    if v < lo or v > hi:
        c.flags |= INVALID | INV_CVI
        return (lo if a.neg else hi) & M64
    if inexact:
        c.flags |= INEXACT | (ROUNDED_UP if up else 0)
    return v & M64


def op_fromi(c, rf, v, bits, signed, scale):
    x = v & ((1 << bits) - 1)
    if signed and x >> (bits - 1):
        x -= 1 << bits
    if x == 0:
        return zero(rf, False)
    return round_real(c, rf, rf.P, x < 0, Dy(abs(x), scale))


def op_make(c, rf, neg, sig, exp):
    if sig == 0:
        return zero(rf, neg)
    return round_real(c, rf, rf.P, neg, Dy(sig, exp))


def special1(c, f, A):
    """The one-operand operations' NaN, unsupported, infinity and zero cases."""
    a = c.read(f, A)
    if a.kind == 'unsup':
        return a, invalid(c, f, INV_UNSUP)
    if a.kind == 'nan':
        return a, nan_result(c, f, [a])
    if a.kind == 'inf':
        return a, inf(f, a.neg)
    if a.kind == 'zero':
        return a, zero(f, a.neg)
    return a, None


def op_rint(c, f, A, raise_inexact):
    a, r = special1(c, f, A)
    if r is not None:
        return r
    n, inexact, up = step(a.mag, 0, c.rm, a.neg)
    if raise_inexact and inexact:
        c.flags |= INEXACT | (ROUNDED_UP if up else 0)
    if n == 0:
        return zero(f, a.neg)
    return round_real(c, f, f.P, a.neg, Dy(n, 0))


def op_scaleb(c, f, A, n):
    a, r = special1(c, f, A)
    if r is not None:
        return r
    return round_real(c, f, f.P, a.neg, a.mag.scaled(n))


def op_logb(c, f, A):
    a = c.read(f, A)
    if a.kind == 'unsup':
        return invalid(c, f, INV_UNSUP)
    if a.kind == 'nan':
        return nan_result(c, f, [a])
    if a.kind == 'inf':
        return inf(f, False)
    if a.kind == 'zero':
        c.flags |= DIVZERO
        return inf(f, True)
    e = a.mag.ilog2()
    if e == 0:
        return zero(f, False)
    return round_real(c, f, f.P, e < 0, Dy(abs(e), 0))


def op_sig(c, f, A):
    a, r = special1(c, f, A)
    if r is not None:
        return r
    return round_real(c, f, f.P, a.neg, a.mag.scaled(-a.mag.ilog2()))


def op_rem(c, f, A, B, how, max_step):
    """(result, quotient's low three bits, partial)."""
    a, b = c.read(f, A), c.read(f, B)
    if 'unsup' in (a.kind, b.kind):
        return invalid(c, f, INV_UNSUP), 0, 0
    if 'nan' in (a.kind, b.kind):
        return nan_result(c, f, [a, b]), 0, 0
    if a.kind == 'inf' or b.kind == 'zero':
        return invalid(c, f, INV_REM), 0, 0
    if a.kind == 'zero':
        return zero(f, a.neg), 0, 0
    if b.kind == 'inf':
        return round_real(c, f, f.P, a.neg, a.mag), 0, 0
    # exact magnitudes |a| = na * 2^ea, |b| = nb * 2^eb
    na, ea, nb, eb = a.mag.n, a.mag.e, b.mag.n, b.mag.e
    D = a.mag.ilog2() - b.mag.ilog2()
    partial = bool(max_step) and D > max_step
    if partial:
        bs = D - max_step               # b scaled by 2^bs
        q = 0
    else:
        bs = 0
    # the quotient |a| / (|b| * 2^bs) = (na * 2^ea) / (nb * 2^(eb + bs))
    t = ea - (eb + bs)
    N, Dd = (na << t, nb) if t >= 0 else (na, nb << -t)
    q, rr = divmod(N, Dd)
    if not partial and how == REM_NEAREST and (2 * rr > Dd or (2 * rr == Dd and q & 1)):
        q += 1
    # r = |a| - q * |b| * 2^bs, exactly
    s = sadd((na, ea), (-q * nb, eb + bs))
    if s[0] == 0:
        return zero(f, a.neg), q & 7, int(partial)
    rneg = a.neg != (s[0] < 0)
    return round_real(c, f, f.P, rneg, Dy(abs(s[0]), s[1])), q & 7, int(partial)


def signed_cmp(a, b):
    """-1, 0, 1 for two non-NaN operands (zeros equal)."""
    va = value_of(a)
    vb = value_of(b)
    return (va > vb) - (va < vb)


INF_BIG = 1 << 40000


def value_of(x):
    """An operand's exact value as an integer on one scale (2^-20000) for comparing;
    infinities beyond every finite value of every format."""
    if x.kind == 'zero':
        return 0
    if x.kind == 'inf':
        return -INF_BIG if x.neg else INF_BIG
    # every finite value of the three formats is n * 2^e with e >= -16445 - 64
    v = x.mag.n << (x.mag.e + 20000)
    return -v if x.neg else v


def op_cmp(c, f, A, B, signalling):
    a, b = c.read(f, A), c.read(f, B)
    if 'unsup' in (a.kind, b.kind):
        c.flags |= INVALID | INV_UNSUP
        return UN
    if 'nan' in (a.kind, b.kind):
        if a.snan or b.snan:
            c.flags |= INVALID | INV_SNAN
        if signalling:
            c.flags |= INVALID | INV_CMP
        return UN
    o = signed_cmp(a, b)
    return LT if o < 0 else GT if o > 0 else EQ


def op_minmax(c, f, A, B, how):
    a, b = c.read(f, A), c.read(f, B)
    if 'unsup' in (a.kind, b.kind):
        return invalid(c, f, INV_UNSUP)
    if 'nan' in (a.kind, b.kind):
        if a.snan or b.snan:
            c.flags |= INV_SNAN
        c.flags |= INVALID | INV_CMP
        return clean(f, B)

    def read_as(x, V):
        return zero(f, x.neg) if x.kind == 'zero' else clean(f, V)
    if a.kind == 'zero' and b.kind == 'zero':
        return read_as(b, B)
    o = signed_cmp(a, b)
    take_a = o > 0 if how == 1 else o < 0
    return read_as(a, A) if take_a else read_as(b, B)


def op_class(arch, f, A):
    a = decode(f, A, arch)
    k = {'zero': C_ZERO, 'inf': C_INF, 'unsup': C_UNSUPPORTED}.get(a.kind)
    if a.kind == 'fin':
        k = C_SUBNORMAL if a.sub else C_NORMAL
    elif a.kind == 'nan':
        k = C_SNAN if a.snan else C_QNAN
    return k | (C_NEG if a.neg else 0)


def op_quiet(arch, f, A):
    a = decode(f, A, arch)
    if a.kind != 'nan' or not a.snan:
        return clean(f, A)
    if arch.snan == 'legacy':
        return arch.dnan[f.name]
    return nan_pack(f, a.neg, nan_left(a) | (1 << 63))


# ---- one case --------------------------------------------------------------------------

ZV = (0, 0)
out_lines = []
group_counts = {}
current_group = ['']


def hexv(v):
    return '%04x%016x' % (v[0] & 0xFFFF, v[1] & M64)


def h64(x):
    return '%x' % (x & M64)


def emit(op, rf, f, arch, rm, ctx, args, A, B, Dd, R, x0=0, x1=0):
    out_lines.append('%s %s %s %s %s %d %d %d %d %s %s %s %s %s -> %s %08x %x %x' % (
        op, rf.name, f.name, arch.name, RM_NAMES[rm], ctx.prec, ctx.ftz, ctx.daz, ctx.wrap,
        h64(args[0]), h64(args[1]), hexv(A), hexv(B), hexv(Dd), hexv(R), ctx.flags, x0, x1))
    group_counts[current_group[0]] = group_counts.get(current_group[0], 0) + 1


def run(op, rf, f, arch, rm, A=ZV, B=ZV, Dd=ZV, prec=0, ftz=0, daz=0, wrap=0, args=(0, 0)):
    c = Ctx(arch, rm, prec, ftz, daz, wrap)
    x0 = x1 = 0
    if op in ('add', 'sub'):
        R = op_addsub(c, rf, f, A, B, op == 'sub')
    elif op == 'mul':
        R = op_mul(c, rf, f, A, B)
    elif op == 'div':
        R = op_div(c, rf, f, A, B)
    elif op == 'sqrt':
        R = op_sqrt(c, rf, f, A)
    elif op == 'fma':
        R = op_fma(c, rf, f, A, B, Dd, args[0], 0)
    elif op == 'fmas':
        R = op_fma(c, rf, f, A, B, Dd, args[0], args[1])
    elif op == 'rem':
        R, x0, x1 = op_rem(c, f, A, B, args[0], args[1])
    elif op == 'rint':
        R = op_rint(c, f, A, bool(args[0]))
    elif op == 'scaleb':
        R = op_scaleb(c, f, A, args[0])
    elif op == 'logb':
        R = op_logb(c, f, A)
    elif op == 'sig':
        R = op_sig(c, f, A)
    elif op == 'cvt':
        R = op_convert(c, rf, f, A)
    elif op == 'widen':
        R = op_widen(rf, f, A)
    elif op == 'toi':
        R = (0, op_toi(c, f, A, args[0] & 0xFF, bool(args[0] >> 8), rm, args[1]))
    elif op == 'fromi':
        R = op_fromi(c, rf, A[1], args[0] & 0xFF, bool(args[0] >> 8), args[1])
    elif op == 'make':
        R = op_make(c, rf, bool(args[0]), A[1], args[1])
    elif op == 'cmp':
        R = (0, op_cmp(c, f, A, B, bool(args[0])))
    elif op == 'minmax':
        R = op_minmax(c, f, A, B, args[0])
    elif op == 'class':
        R = (0, op_class(arch, f, A))
    elif op == 'quiet':
        R = op_quiet(arch, f, A)
    else:
        raise ValueError(op)
    emit(op, rf, f, arch, rm, c, args, A, B, Dd, R, x0, x1)


# ---- operands ----------------------------------------------------------------------------


def v32(x):
    return (0, x)


def v64(x):
    return (0, x)


def vx(se, m):
    return (se, m)


def b_bits(F, neg, field, frac):
    fb = frac_bits(F)
    return (0, (int(neg) << (fb + F.ebits)) | (field << fb) | frac)


def val(F, neg, n, e):
    """An exactly representable value n * 2^e of F."""
    return encode(F, neg, n, e)


EDGE_CACHE = {}


def edges(F):
    if F.name not in EDGE_CACHE:
        EDGE_CACHE[F.name] = make_edges(F)
    return list(EDGE_CACHE[F.name])


def make_edges(F):
    """The edge list of a format (B32/B64 about 36 values, X80 about 46)."""
    P, fb = F.P, frac_bits(F)
    one = val(F, False, 1, 0)
    ulp1 = (1 << (P - 1)) + 1
    L = [
        zero(F, False), zero(F, True),
        val(F, False, 1, F.emin - fb), val(F, True, 2, F.emin - fb),          # smallest subnormal, twice it
        val(F, False, (1 << fb) - 1, F.emin - fb),                           # largest subnormal
        val(F, False, 1, F.emin), val(F, True, ulp1, F.emin - fb),           # smallest normal, + ulp
        one, val(F, True, 1, 0),
        val(F, False, ulp1, -fb),                                            # 1 + ulp
        val(F, False, (1 << P) - 1, -P),                                     # 1 - ulp/2
        val(F, False, 3, -1), val(F, True, 3, -1),                           # 1.5
        val(F, False, 1, 1), val(F, False, 3, 0), val(F, True, 5, -1),      # 2, 3, -2.5
        val(F, False, (1 << P) - 1, F.emax - fb), val(F, True, (1 << P) - 1, F.emax - fb),  # max
        val(F, False, (1 << P) - 2, F.emax - fb),                           # max - ulp
        val(F, False, 1, F.emax),                                            # 2^emax
        val(F, False, 1, P), val(F, True, (1 << P) - 1, 0),                 # 2^p, -(2^p - 1)
        inf(F, False), inf(F, True),
        val(F, False, 0x1999999999999999 >> (64 - P) | 1, -P - 3),          # about 0.1
        val(F, True, 1, F.emin + 1),
    ]
    if F is X80:
        L += [
            vx(0x7FFF, 0xC000000000000000), vx(0x7FFF, 0xC000000000000123),  # quiet NaNs
            vx(0xFFFF, 0xE00000000000DEAD),
            vx(0x7FFF, 0x8000000000000001), vx(0xFFFF, 0xBFFFFFFFFFFFFFFF),  # signalling NaNs
            vx(0x0000, 0x8000000000000001), vx(0x8000, 0xC000000000000000),  # pseudo-denormals
            vx(0x3FFF, 0x4000000000000000), vx(0x7FFF, 0x0000000000000000),  # unnormal, pseudo-inf
            vx(0x7FFF, 0x4000000000000001),                                  # pseudo-NaN
            vx(0x0000, 0x0000000000000001), vx(0x0000, 0x7FFFFFFFFFFFFFFF),  # x80 subnormals
            val(F, False, 1, 63), val(F, True, 1, 64), val(F, False, 1, 65),
            val(F, False, 1, -63), val(F, True, 3, -65),
            val(F, False, (1 << 64) - 1, 0), val(F, False, (1 << 63) + 1, 0),
            val(F, False, 1, 16383 - 64),
        ]
    else:
        qb = 1 << (fb - 1)
        emask = (1 << F.ebits) - 1
        L += [
            b_bits(F, False, emask, qb), b_bits(F, False, emask, qb | 0x123),    # quiet NaNs
            b_bits(F, True, emask, qb | (qb >> 1) | 0xDEAD),
            b_bits(F, False, emask, 1), b_bits(F, True, emask, qb - 1),          # signalling NaNs
            val(F, True, (1 << fb) - 1, F.emin - fb),
            val(F, False, 1, -1), val(F, True, ulp1, -fb - 1),
            val(F, False, (1 << P) - 1, 1 - P),                                  # 2 - ulp
        ]
    return L


def near_underflow(F):
    """Values whose sums, products and quotients fall near the smallest normal."""
    fb, P = frac_bits(F), F.P
    m = F.emin
    return [
        val(F, False, 1, m), val(F, False, (1 << fb) - 1, m - fb),          # min normal, largest subnormal
        val(F, False, (1 << P) - 1, -P), val(F, True, (1 << fb) - 2, m - fb),  # 1 - ulp/2
        val(F, False, (1 << (P - 1)) + 1, m - fb),                          # min normal + ulp
        val(F, False, (1 << P) - 3, -P),                                     # 1 - 3ulp/2
        val(F, False, (1 << (P - 1)) + 1, -fb), val(F, True, 1, -1),        # 1 + ulp, -0.5
        val(F, False, 3, -1), val(F, False, 1, 1), val(F, False, (1 << P) - 1, 1 - P),  # 2 - ulp
        val(F, False, 3, m - 2),                                             # 0.75 * min normal
        val(F, True, 1, m - fb), val(F, False, 5, m - 3),
        val(F, False, (1 << P) - 1, m - fb + 1), val(F, False, (1 << (P - 1)) + 1, -P),
    ]


def near_overflow(F):
    fb, P, M = frac_bits(F), F.P, F.emax
    return [
        val(F, False, (1 << P) - 1, M - fb), val(F, True, (1 << P) - 2, M - fb),
        val(F, False, 1, M), val(F, False, 3, M - 1), val(F, False, (1 << P) - 1, M - fb - 1),
        val(F, False, 1, 1), val(F, False, (1 << P) - 1, 1 - P), val(F, False, (1 << (P - 1)) + 1, -fb),
        val(F, True, 3, -1), val(F, False, 1, -1), val(F, False, 1, F.emin), val(F, False, 3, F.emin - 1),
    ]


class Rng(random.Random):
    def random_bool(self):
        return bool(self.getrandbits(1))


def rand_val(F, rng, kind=None):
    """A random value of F: any bits, near 1, near under- or overflow, subnormal."""
    P, fb = F.P, frac_bits(F)
    k = rng.randrange(8) if kind is None else kind
    neg = rng.random_bool()
    if k == 0:                                      # any bits
        if F is X80:
            se = rng.getrandbits(16)
            m = rng.getrandbits(64)
            if rng.randrange(8):
                m |= 1 << 63
            return (se, m)
        return (0, rng.getrandbits(fb + F.ebits + 1))
    frac = rng.getrandbits(P - 1)
    if k in (1, 2):
        e = rng.randrange(-30, 30)
    elif k == 3:
        e = F.emin + rng.randrange(-3, 4)
    elif k == 4:
        e = F.emax - rng.randrange(0, 4)
    elif k == 5:                                    # subnormal
        n = rng.getrandbits(fb) | 1
        return val(F, neg, n, F.emin - fb)
    elif k == 6:
        e = rng.randrange(F.emin, F.emax + 1)
    else:                                           # few significant bits
        return val(F, neg, rng.getrandbits(6) | 1, rng.randrange(-40, 40))
    n, L = (1 << (P - 1)) | frac, e - fb
    if L < F.emin - fb:                             # below the normal range: drop low bits
        n, L = n >> (F.emin - fb - L), F.emin - fb
    return val(F, neg, n | 1, L)


def rand_pair(F, rng):
    a = rand_val(F, rng)
    r = rng.randrange(4)
    if r == 0:
        # near-equal or near-negative (cancellation)
        da = decode(F, a, None)
        if da.kind == 'fin':
            n, e = da.mag.n, da.mag.e
            n2 = n + rng.randrange(-3, 4)
            if n2 > 0:
                b = round_exact(F, rng.random_bool(), n2, e)
                if b is not None:
                    return a, b
    return a, rand_val(F, rng)


def round_exact(F, neg, n, e):
    """n * 2^e if F represents it exactly, else None."""
    try:
        x = Dy(n, e)
        L = max(x.ilog2() - F.P + 1, F.emin - F.P + 1)
        q, exact, _ = x.split(L)
        if not exact or q == 0 or not below(q, L, F.emax + 1):
            return None
        return encode(F, neg, q, L)
    except AssertionError:
        return None


# ---- the groups ---------------------------------------------------------------------------

MODES = range(5)
FMT_SET = [(B32, 'ppc'), (B64, 'ppc'), (X80, 'x87')]


def group(name):
    current_group[0] = name
    group_counts.setdefault(name, 0)


def gen():
    t0 = time.time()

    group('arith-edges')
    for F, an in FMT_SET:
        E = edges(F)
        for op in ('add', 'sub', 'mul', 'div'):
            for rm in MODES:
                for a in E:
                    for b in E:
                        run(op, F, F, ARCHS[an], rm, a, b)

    group('arith-after')
    for F in (B32, B64):
        U = near_underflow(F)
        for op in ('add', 'sub', 'mul', 'div'):
            for rm in MODES:
                for a in U:
                    for b in U:
                        run(op, F, F, ARCHS['sse'], rm, a, b)

    group('sqrt-edges')
    for F, an in FMT_SET + [(B32, 'sse'), (B64, 'mips')]:
        for rm in MODES:
            for a in edges(F) + near_underflow(F):
                run('sqrt', F, F, ARCHS[an], rm, a)

    group('narrow')
    E = edges(B64) + [v64(0x3FF0000010000000), v64(0x3FF0000010000001), v64(0x380FFFFFF0000000),
                      v64(0x380FFFFFE0000000), v64(0x47EFFFFFF0000000), v64(0x47EFFFFFEFFFFFFF),
                      v64(0x36A0000000000000), v64(0x3698000000000000)]
    for op in ('add', 'sub', 'mul', 'div'):
        for rm in MODES:
            for a in E[::1]:
                for b in E[::2]:
                    run(op, B32, B64, ARCHS['ppc'], rm, a, b)
    for rm in MODES:
        for a in E:
            run('sqrt', B32, B64, ARCHS['ppc'], rm, a)

    group('x80-prec')
    NP = []
    for p in (24, 53):
        for d in (0, 1, -1, 2):
            NP.append(val(X80, False, (1 << 63) + (1 << (63 - p)) + d * 1, -63))   # 1 + half-ulp(p) +- d
        NP.append(val(X80, True, (1 << 63) + (3 << (63 - p)), -63))
        NP.append(val(X80, False, (1 << 64) - (1 << (63 - p)), -63))
    NP += [val(X80, False, 3, -1), val(X80, False, 1, 0), val(X80, False, 5, 0), val(X80, True, 7, -3),
           val(X80, False, (1 << 64) - 1, 16383 - 63), val(X80, False, 1, -16382),
           val(X80, False, 3, -16384), val(X80, False, 1, -16400),
           val(X80, False, 0x5555555555555555, -16382 - 63), val(X80, True, (1 << 63) - 1, -16382 - 63)]
    for p in (24, 53):
        for op in ('add', 'mul', 'div'):
            for rm in MODES:
                for a in NP:
                    for b in NP:
                        run(op, X80, X80, ARCHS['x87'], rm, a, b, prec=p)
        for rm in MODES:
            for a in NP + edges(X80):
                run('sqrt', X80, X80, ARCHS['x87'], rm, a, prec=p)

    group('fma-edges')
    for F in (B32, B64):
        E = edges(F)
        sel = [E[i] for i in (0, 1, 2, 4, 5, 7, 8, 9, 10, 16, 19, 22, 23, 26, 29, 31)]
        for rm in MODES:
            for a in sel:
                for b in sel:
                    for d in sel:
                        run('fma', F, F, ARCHS['ppc'], rm, a, b, d, args=(0, 0))

    group('fma-variants')
    rng = Rng(0xF3A)
    for F in (B32, B64):
        for an in ('ppc', 'xtensa'):
            for neg in (1, 2, 4, 8, 6, 15):
                for k in range(300):
                    a, b, d = rand_val(F, rng), rand_val(F, rng), rand_val(F, rng)
                    if k % 4 == 0:
                        # d near -(a*b): the product rounded, nudged
                        pc = Ctx(ARCHS['ppc'], RNE)
                        p = op_mul(pc, F, F, a, b)
                        pd = decode(F, p, None)
                        if pd.kind == 'fin':
                            n2 = pd.mag.n + rng.randrange(-2, 3)
                            dd = round_exact(F, not pd.neg if not (neg & 2) else pd.neg, max(n2, 1), pd.mag.e)
                            if dd is not None:
                                d = dd
                    run('fma', F, F, ARCHS[an], rng.randrange(5), a, b, d, args=(neg, 0))
    for k in range(4000):
        a, b, d = rand_val(B32, rng), rand_val(B32, rng), rand_val(B32, rng)
        run('fmas', B32, B32, ARCHS['xtensa'], rng.randrange(5), a, b, d,
            args=(rng.choice((0, 1, 2)), rng.randrange(-190, 191)))
    for k in range(1000):
        a, b, d = rand_val(B64, rng), rand_val(B64, rng), rand_val(B64, rng)
        run('fma', B32, B64, ARCHS['ppc'], rng.randrange(5), a, b, d, args=(rng.randrange(16), 0))

    group('nan-rules')
    for an, fmts in (('mips', (B32, B64)), ('ppc', (B32, B64)), ('xtensa', (B32,)),
                     ('sse', (B32, B64)), ('x87', (X80,))):
        arch = ARCHS[an]
        for F in fmts:
            if F is X80:
                qn, qn2 = vx(0x7FFF, 0xC000000000000ABC), vx(0xFFFF, 0xC000000000000DEF)
                sn, sn2 = vx(0x7FFF, 0x8000000000000123), vx(0xFFFF, 0x8000000000000456)
            else:
                fb, emask = frac_bits(F), (1 << F.ebits) - 1
                qb = 1 << (fb - 1)
                hi_q = arch.snan != 'legacy'           # which top-bit value means quiet
                qa = (qb if hi_q else 0)
                sa = (0 if hi_q else qb)
                qn, qn2 = b_bits(F, False, emask, qa | 0xABC), b_bits(F, True, emask, qa | 0xDEF)
                sn, sn2 = b_bits(F, False, emask, sa | 0x123), b_bits(F, True, emask, sa | 0x456)
            V = [qn, qn2, sn, sn2, val(F, False, 1, 0), inf(F, False), zero(F, False)]
            for a in V:
                for op in ('sqrt', 'rint', 'class', 'quiet'):
                    args = (1, 0) if op == 'rint' else (0, 0)
                    run(op, F, F, arch, RNE, a, args=args)
                for rf in (B32, B64, X80):
                    run('cvt', rf, F, arch, RNE, a)
                run('toi', F, F, arch, RNE, a, args=(32 | 256, 0))
                for b in V:
                    for op in ('add', 'sub', 'mul', 'div', 'rem'):
                        run(op, F, F, arch, RNE, a, b)
                    run('cmp', F, F, arch, RNE, a, b, args=(0, 0))
                    run('cmp', F, F, arch, RNE, a, b, args=(1, 0))
                    run('minmax', F, F, arch, RNE, a, b, args=(0, 0))
                    run('minmax', F, F, arch, RNE, a, b, args=(1, 0))
                    if F is not X80:
                        for d in V:
                            run('fma', F, F, arch, RNE, a, b, d, args=(0, 0))
                            run('fma', F, F, arch, RNE, a, b, d, args=(ORDER_ADB | NEG_RESULT, 0))

    group('ftz-daz')
    for F in (B32, B64):
        U = near_underflow(F)[:12]
        for op in ('add', 'sub', 'mul', 'div'):
            for rm in MODES:
                for a in U:
                    for b in U:
                        run(op, F, F, ARCHS['sse'], rm, a, b, ftz=FTZ_TINY)
                        run(op, F, F, ARCHS['sse'], rm, a, b, daz=1)
                        run(op, F, F, ARCHS['sse'], rm, a, b, ftz=FTZ_TINY, daz=1)
                        run(op, F, F, ARCHS['mips'], rm, a, b, ftz=FTZ_SUBNORMAL)

    group('wrap')
    for F, rf, an in ((B64, B64, 'ppc'), (B64, B32, 'ppc'), (X80, X80, 'x87')):
        W = near_overflow(F)[:6] + near_underflow(F)[:6]
        if rf is B32:
            W = W[:6] + [v64(0x47EFFFFFE0000000), v64(0x380FFFFFE0000000), v64(0x3690000000000000),
                         v64(0x3810000000000000), v64(0x4000000000000000), v64(0x3FE0000000000000)]
        for op in ('add', 'mul', 'div'):
            for rm in MODES:
                for w in (1, 2, 3):
                    for a in W:
                        for b in W:
                            run(op, rf, F, ARCHS[an], rm, a, b, wrap=w)

    group('convert')
    rng = Rng(0xC0)
    for f in (B32, B64, X80):
        for rf in (B32, B64, X80):
            for an in (('ppc', 'sse') if f is not X80 and rf is not X80 else ('x87', 'ppc')):
                for rm in MODES:
                    for a in edges(f) + near_underflow(f):
                        run('cvt', rf, f, ARCHS[an], rm, a)
            for k in range(500):
                run('cvt', rf, f, ARCHS['sse' if k & 1 else 'ppc'], rng.randrange(5), rand_val(f, rng))
            if rf.P >= f.P:
                for a in edges(f):
                    run('widen', rf, f, ARCHS['ppc'], RNE, a)
            for k in range(100):
                if rf.P >= f.P:
                    run('widen', rf, f, ARCHS['ppc'], RNE, rand_val(f, rng))

    group('to_int')
    rng = Rng(0x701)
    for F in (B32, B64, X80):
        ib = []
        for bits in (16, 32, 64):
            for s in (1, -1):
                for k in (bits - 1, bits):
                    if k < F.P + 70:
                        for d in (-1, 0, 1):
                            n = (1 << k) + d
                            v = round_exact(F, s < 0, n, 0)
                            if v is not None:
                                ib.append(v)
        for n2 in (1, 3, 5, 7):
            for s in (False, True):
                ib.append(val(F, s, n2, -1))
                ib.append(val(F, s, (n2 << (F.P - 4)) + 1, -(F.P - 3)))
        vals = edges(F) + ib
        for bits in (16, 32, 64):
            for signed in (0, 1):
                for rm in MODES:
                    for a in vals:
                        run('toi', F, F, ARCHS['x87' if F is X80 else 'ppc'], rm, a,
                            args=(bits | signed << 8, 0))
                    for k in range(100):
                        run('toi', F, F, ARCHS['sse'], rm, rand_val(F, rng),
                            args=(bits | signed << 8, rng.randrange(-4, 5)))
    for t in range(16):
        for signed in (0, 1):
            for a in edges(B32)[:24]:
                run('toi', B32, B32, ARCHS['xtensa'], rng.randrange(5), a, args=(32 | signed << 8, t))

    group('from_int, make')
    rng = Rng(0xF01)
    for rf in (B32, B64, X80):
        an = 'x87' if rf is X80 else 'ppc'
        for bits in (16, 32, 64):
            iv = [0, 1, 2, 3, (1 << (bits - 1)) - 1, 1 << (bits - 1), (1 << (bits - 1)) + 1,
                  (1 << bits) - 1, (1 << bits) - 2, (1 << 24) + 1, (1 << 53) + 1, 0x123456789ABCDEF1,
                  M64, 1 << 63, (1 << 25) - 1, 0x7FFFFFFFFFFFFC00]
            for signed in (0, 1):
                for rm in MODES:
                    for v in iv:
                        run('fromi', rf, rf, ARCHS[an], rm, (0, v & M64), args=(bits | signed << 8, 0))
                    for k in range(40):
                        run('fromi', rf, rf, ARCHS[an], rm, (0, rng.getrandbits(64)),
                            args=(bits | signed << 8, rng.randrange(-200, 200)))
        for rm in MODES:
            for k in range(300):
                sig = rng.getrandbits(rng.choice((8, 24, 53, 64)))
                e = rng.choice((rng.randrange(-100, 100), rf.emin - rng.randrange(0, 80),
                                rf.emax - rng.randrange(0, 70)))
                run('make', rf, rf, ARCHS[an], rm, (0, sig), args=(rng.getrandbits(1), e))

    group('round_int')
    for F, an in FMT_SET:
        vals = edges(F) + [val(F, s, n, -1) for s in (False, True) for n in (1, 3, 5, 7, 9)] + \
               [val(F, s, (1 << (F.P - 1)) + 1, -F.P + 2) for s in (False, True)] + \
               [val(F, False, (1 << F.P) - 1, -1), val(F, True, (1 << F.P) - 3, -1)]
        for rm in MODES:
            for ri in (0, 1):
                for a in vals:
                    run('rint', F, F, ARCHS[an], rm, a, args=(ri, 0))

    group('compare, minmax')
    for F, an in FMT_SET + [(B32, 'mips'), (B64, 'sse')]:
        E = edges(F)
        for a in E:
            for b in E:
                run('cmp', F, F, ARCHS[an], RNE, a, b, args=(0, 0))
                run('cmp', F, F, ARCHS[an], RNE, a, b, args=(1, 0))
    for F in (B32, B64):
        E = edges(F)
        for daz in (0, 1):
            for how in (0, 1):
                for a in E:
                    for b in E:
                        run('minmax', F, F, ARCHS['sse'], RNE, a, b, daz=daz, args=(how, 0))

    group('rem')
    rng = Rng(0x4E3)
    for F, an in FMT_SET:
        E = edges(F)
        for how in (0, 1):
            for a in E:
                for b in E[::2]:
                    run('rem', F, F, ARCHS[an], RNE, a, b, args=(how, 0))
            for k in range(1000):
                a, b = rand_val(F, rng), rand_val(F, rng)
                run('rem', F, F, ARCHS[an], RNE, a, b, args=(how, 0))
    for how in (0, 1):
        for k in range(1500):
            diff = rng.randrange(0, 201)
            eb = rng.randrange(-300, 300)
            b = val(X80, rng.random_bool(), (1 << 63) | rng.getrandbits(63), eb - 63)
            a = val(X80, rng.random_bool(), (1 << 63) | rng.getrandbits(63), eb + diff - 63)
            run('rem', X80, X80, ARCHS['x87'], RNE, a, b, args=(how, 63))

    group('scaleb, logb, sig')
    NS = [0, 1, -1, 2, -2, 23, -24, 52, -53, 127, -149, 1023, -1074, 16383, -16445, 100000, -100000]
    for F, an in FMT_SET:
        E = edges(F)
        for rm in MODES:
            for a in E:
                for n in NS[:16]:
                    run('scaleb', F, F, ARCHS[an], rm, a, args=(n, 0))
        for a in E + near_underflow(F):
            run('logb', F, F, ARCHS[an], RNE, a)
            run('sig', F, F, ARCHS[an], RNE, a)
    for a in edges(X80):
        run('scaleb', X80, X80, ARCHS['x87'], RNE, a, args=(NS[16], 0))

    group('class, quiet')
    for an, arch in ARCHS.items():
        for F in (B32, B64, X80):
            for a in edges(F):
                run('class', F, F, arch, RNE, a)
                run('quiet', F, F, arch, RNE, a)

    group('random')
    rng = Rng(0x5A11)
    for F in (B32, B64, X80):
        for op in ('add', 'sub', 'mul', 'div', 'sqrt'):
            for rm in MODES:
                for k in range(600):
                    an = 'x87' if F is X80 else ('ppc' if k & 1 else 'sse')
                    a, b = rand_pair(F, rng)
                    run(op, F, F, ARCHS[an], rm, a, b)

    fast_paths()
    return time.time() - t0


def rand_sig(F, rng):
    """A significand of F's P bits (top bit set): a pattern that carries, ties or cancels
    (all ones, one bit, one bit and the last), or one of a random number of significant
    bits (so products and sums often land exactly on or next to a rounding point)."""
    P, top = F.P, 1 << (F.P - 1)
    k = rng.randrange(10)
    if k == 0:
        return (1 << P) - 1
    if k == 1:
        return top
    if k == 2:
        return top | rng.choice((1, 3, top >> 1, (top >> 1) | 1))
    if k == 3:
        return (1 << P) - 1 - rng.randrange(4)
    nb = rng.randrange(1, P + 1)
    n = (1 << (nb - 1)) | rng.getrandbits(nb - 1) | 1 if nb > 1 else 1
    return n << (P - nb)


def rand_exp(F, rng):
    """A leading exponent: mostly near 1, sometimes near either end of the normal range."""
    k = rng.randrange(8)
    if k == 0:
        return F.emax - rng.randrange(3)
    if k == 1:
        return F.emin + rng.randrange(F.P + 3)
    if k == 2:
        return rng.randrange(F.emin, F.emax + 1)
    return rng.randrange(-30, 31)


def fin_val(F, rng, neg, n, e):
    """(-1)^neg * n * 2^(e - (P - 1)) (n of P bits) if exact in F, else None."""
    return round_exact(F, neg, n, e - (F.P - 1))


def fast_paths():
    """Dense cases for the binary32/binary64 fast paths of the core: every alignment of an
    add, products and fused sums on and next to rounding points, carries out of the
    significand, results at both ends of the normal range, narrowing, integers and
    compares. Every mode; the parameter sets of both tininess rules."""
    group('fast-paths')
    rng = Rng(0xFA57)
    for F in (B32, B64):
        P = F.P
        archs = ('ppc', 'sse')
        for d in range(P + 12):
            for k in range(24):
                ea = rand_exp(F, rng)
                a = fin_val(F, rng, rng.random_bool(), rand_sig(F, rng), ea)
                b = fin_val(F, rng, rng.random_bool(), rand_sig(F, rng), ea - d)
                if a is None or b is None:
                    continue
                if k & 1:
                    a, b = b, a
                op = 'sub' if k & 2 else 'add'
                for rm in MODES:
                    run(op, F, F, ARCHS[archs[(k >> 2) & 1]], rm, a, b)
        for k in range(3000):
            ea, eb = rand_exp(F, rng), rand_exp(F, rng)
            if rng.randrange(2):
                eb = rng.randrange(-30, 31) - ea + rng.choice((0, F.emax, F.emin))
            a = fin_val(F, rng, rng.random_bool(), rand_sig(F, rng), ea)
            b = fin_val(F, rng, rng.random_bool(), rand_sig(F, rng), eb)
            if a is None or b is None:
                continue
            for rm in MODES:
                run('mul', F, F, ARCHS[archs[k & 1]], rm, a, b)
                if k % 3 == 0:
                    run('div', F, F, ARCHS[archs[k & 1]], rm, a, b)
        for k in range(3000):
            ea, eb = rand_exp(F, rng), rng.randrange(-30, 31)
            a = fin_val(F, rng, rng.random_bool(), rand_sig(F, rng), ea)
            b = fin_val(F, rng, rng.random_bool(), rand_sig(F, rng), eb)
            if a is None or b is None:
                continue
            neg = rng.choice((0, 0, 1, 2, 3, 4, 8, 12))
            pc = Ctx(ARCHS['ppc'], RNE)
            p = op_mul(pc, F, F, a, b)
            pd = decode(F, p, None)
            d = None
            if k % 3 != 2 and pd.kind == 'fin':
                # the addend near the product: cancelling (opposite sign) or not, nudged by
                # a few units, or shifted to any alignment below or above it
                sh = 0 if k % 3 == 0 else rng.randrange(-P - 12, P + 12)
                n2 = max(pd.mag.n + rng.randrange(-3, 4), 1)
                dneg = pd.neg != bool(neg & 2)
                if rng.randrange(3):
                    dneg = not dneg
                d = round_exact(F, dneg, n2, pd.mag.e + sh)
            if d is None:
                d = fin_val(F, rng, rng.random_bool(), rand_sig(F, rng), rand_exp(F, rng))
            if d is None:
                continue
            for rm in MODES:
                run('fma', F, F, ARCHS[archs[k & 1]], rm, a, b, d, args=(neg, 0))
            sc = rng.randrange(-200, 201)
            run('fmas', F, F, ARCHS['xtensa' if F is B32 else 'ppc'], rng.randrange(5), a, b, d,
                args=(rng.choice((0, 1, 2)), sc))
        for k in range(1000):
            if k & 1:
                n = rng.getrandbits(rng.randrange(1, P // 2 + 1)) | 1
                n = n * n + rng.randrange(-1, 2)
                if n <= 0:
                    continue
                a = round_exact(F, False, n, 2 * rng.randrange(-60, 20))
            else:
                a = fin_val(F, rng, False, rand_sig(F, rng), rand_exp(F, rng))
            if a is None:
                continue
            for rm in MODES:
                run('sqrt', F, F, ARCHS[archs[k & 1]], rm, a)
        for k in range(1000):
            e = rng.randrange(-8, P + 3)
            if rng.randrange(4) == 0:
                n = (rng.getrandbits(P) | 1) >> rng.randrange(P) << 1 | 1
                a = round_exact(F, rng.random_bool(), n, -1)        # a tie
            else:
                a = fin_val(F, rng, rng.random_bool(), rand_sig(F, rng), e)
            if a is None:
                continue
            for rm in MODES:
                run('rint', F, F, ARCHS[archs[k & 1]], rm, a, args=(k & 2, 0))
        for k in range(1500):
            bits = rng.choice((16, 32, 32, 64, 64))
            e = rng.choice((rng.randrange(-3, bits + 2), rng.randrange(-30, 70)))
            a = fin_val(F, rng, rng.random_bool(), rand_sig(F, rng), e)
            if a is None:
                continue
            scale = rng.choice((0, 0, rng.randrange(-8, 9)))
            for rm in MODES:
                run('toi', F, F, ARCHS[archs[k & 1]], rm, a,
                    args=(bits | rng.randrange(2) << 8, scale))
        for k in range(1500):
            bits = rng.choice((16, 32, 64, 64))
            nb = rng.randrange(1, bits + 1)
            v = (1 << (nb - 1)) | rng.getrandbits(nb - 1) if nb > 1 else 1
            if rng.randrange(2) and nb > P + 1:
                # the bits below the precision: a tie, or a tie and one more
                low = nb - P
                v = (v >> low << low) | (1 << (low - 1)) | rng.choice((0, 0, 1))
            if rng.randrange(4) == 0:
                v = (1 << bits) - v
            scale = rng.choice((0, 0, rng.randrange(-40, 41), rng.randrange(-1100, 1100)))
            for rm in MODES:
                run('fromi', F, F, ARCHS[archs[k & 1]], rm, (0, v & M64),
                    args=(bits | rng.randrange(2) << 8, scale))
        for k in range(2000):
            if k & 1:
                a, b = rand_pair(F, rng)
            else:
                a = fin_val(F, rng, rng.random_bool(), rand_sig(F, rng), rand_exp(F, rng))
                b = fin_val(F, rng, rng.random_bool(), rand_sig(F, rng), rand_exp(F, rng))
                if a is None or b is None:
                    continue
                if k % 4 == 0:
                    b = a if rng.randrange(2) else negate(F, a)
            an = ('ppc', 'sse', 'mips', 'xtensa')[k % 4]
            run('cmp', F, F, ARCHS[an], RNE, a, b, daz=(k >> 3) & 1, args=(rng.randrange(2), 0))
    # narrowing binary64 -> binary32: the top 24 bits carrying, the rest a tie, just
    # under or over one, at every exponent of binary32's range and just outside it
    for k in range(3000):
        top = rand_sig(B32, rng)
        low = rng.choice((0, 1 << 28, (1 << 28) + 1, (1 << 28) - 1, (1 << 29) - 1, 1,
                          rng.getrandbits(29)))
        e = rng.choice((rng.randrange(-30, 31), rng.randrange(-160, -120),
                        rng.randrange(120, 130), rng.randrange(-126, 128)))
        a = fin_val(B64, rng, rng.random_bool(), top << 29 | low, e)
        if a is None:
            continue
        for rm in MODES:
            run('cvt', B32, B64, ARCHS[('ppc', 'sse', 'mips')[k % 3]], rm, a,
                ftz=FTZ_TINY if k % 7 == 0 else 0)
    for k in range(500):
        a = rand_val(B32, rng)
        run('cvt', B64, B32, ARCHS[('ppc', 'sse')[k & 1]], rng.randrange(5), a, daz=k % 5 == 0)


def main():
    if len(sys.argv) != 2:
        sys.stderr.write('usage: gen_fp_vectors.py OUT\n')
        return 2
    secs = gen()
    with open(sys.argv[1], 'w') as f:
        f.write('# fp vectors 1 %d\n' % len(out_lines))
        f.write('# OP RF F ARCH RM PREC FTZ DAZ WRAP ARG0 ARG1 A B D -> R FLAGS X0 X1\n')
        for g, n in group_counts.items():
            f.write('# group %s: %d\n' % (g, n))
        f.write('\n'.join(out_lines))
        f.write('\n')
    sys.stderr.write('gen_fp_vectors: %d cases in %d ms\n' % (len(out_lines), int(secs * 1000)))
    return 0


if __name__ == '__main__':
    sys.exit(main())

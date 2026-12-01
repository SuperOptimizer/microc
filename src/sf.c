/* IEEE 754 binary32 and binary64 arithmetic on bit patterns, with integers only: what the compiler computes floating-point
   constants with. A constant in the output must not depend on how the compiler itself was built (which compiler, -ffast-math
   or not, flush-to-zero set at its start or not) nor on the machine it runs on, and host float arithmetic is all of those.
   Round to nearest, ties to even; no exception flags. A NaN made here (0 / 0, inf - inf, 0 * inf) is the positive quiet one;
   a NaN operand comes out quiet with its sign and payload, the first operand's before the second's (as SSE and A64 do). */
#include "mcc.h"

int sf_inexact; /* set (never cleared here) when a result was rounded, overflowed, or lost bits on the way to an integer */

#define SF_NUM 0
#define SF_ZERO 1
#define SF_INF 2
#define SF_NAN 3

typedef struct {
    int mb, eb; /* fraction and exponent bits: 52, 11 or 23, 8 */
} Fmt;

static Fmt fmt_of(int dbl)
{
    Fmt t;
    t.mb = dbl ? 52 : 23;
    t.eb = dbl ? 11 : 8;
    return t;
}
#define EMAX(t) ((1 << (t).eb) - 1)
#define BIAS(t) ((1 << ((t).eb - 1)) - 1)
#define SIGNBIT(t) ((u64)1 << ((t).mb + (t).eb))
#define FRAC(t) (((u64)1 << (t).mb) - 1)
#define QNAN(t) (((u64)EMAX(t) << (t).mb) | ((u64)1 << ((t).mb - 1)))
#define INF(t) ((u64)EMAX(t) << (t).mb)

/* x = (-1)^s * (m / 2^62) * 2^(e - bias), bit 62 of m set (SF_NUM) */
static int unpack(Fmt t, u64 x, int *s, int *e, u64 *m)
{
    u64 fr = x & FRAC(t);
    int ex = (int)(x >> t.mb) & EMAX(t);
    *s = (int)(x >> (t.mb + t.eb)) & 1;
    *e = ex;
    *m = 0;
    if (ex == EMAX(t))
        return fr ? SF_NAN : SF_INF;
    if (ex == 0) {
        if (!fr)
            return SF_ZERO;
        *e = 1;
        fr <<= 62 - t.mb;
        while (!(fr >> 62 & 1))
            fr <<= 1, --*e;
        *m = fr;
        return SF_NUM;
    }
    *m = (fr | ((u64)1 << t.mb)) << (62 - t.mb);
    return SF_NUM;
}

/* m >> n, with every bit shifted out kept as bit 0 (sticky) */
static u64 shr_sticky(u64 m, int n)
{
    if (n <= 0)
        return m;
    if (n >= 64)
        return m != 0;
    return (m >> n) | ((m & (((u64)1 << n) - 1)) != 0);
}

/* (-1)^s * (m / 2^62) * 2^(e - bias) rounded to the format; m has bit 62 set and bit 63 clear, bit 0 may be sticky */
static u64 pack(Fmt t, int s, int e, u64 m)
{
    int drop = 62 - t.mb;
    u64 q, rem, half = (u64)1 << (drop - 1), r, sign = s ? SIGNBIT(t) : 0;
    if (e >= EMAX(t) + 2) {
        sf_inexact = 1;
        return sign | INF(t); /* (and e + 1 below cannot overflow an int) */
    }
    if (e < 1) { /* subnormal, or zero: the bits below the smallest exponent's unit go */
        m = shr_sticky(m, 1 - e);
        e = 1;
    }
    q = m >> drop;
    rem = m & (((u64)1 << drop) - 1);
    if (rem)
        sf_inexact = 1;
    if (rem > half || (rem == half && (q & 1)))
        q++;
    /* q < 2^mb: exponent field 0 (e is 1); a carry out of the fraction adds one to the exponent field by itself */
    r = ((u64)(e - 1) << t.mb) + q;
    if ((r >> t.mb) >= (u64)EMAX(t)) {
        sf_inexact = 1;
        return sign | INF(t);
    }
    return sign | r;
}

static u64 quiet(Fmt t, u64 x) { return x | ((u64)1 << (t.mb - 1)); }
static int is_nan(Fmt t, u64 x) { return (x & ~SIGNBIT(t)) > INF(t); }

int sf_isnan(u64 x, int dbl) { return is_nan(fmt_of(dbl), x); }
int sf_isfinite(u64 x, int dbl) { Fmt t = fmt_of(dbl); return (x & INF(t)) != INF(t); }
int sf_iszero(u64 x, int dbl) { Fmt t = fmt_of(dbl); return (x & ~SIGNBIT(t)) == 0; }
int sf_sign(u64 x, int dbl) { Fmt t = fmt_of(dbl); return (x & SIGNBIT(t)) != 0; }
u64 sf_neg(u64 x, int dbl) { Fmt t = fmt_of(dbl); return x ^ SIGNBIT(t); }

u64 sf_add(u64 a, u64 b, int dbl)
{
    Fmt t = fmt_of(dbl);
    int sa, sb, ea, eb, ca, cb;
    u64 ma, mb;
    if (is_nan(t, a))
        return quiet(t, a);
    if (is_nan(t, b))
        return quiet(t, b);
    ca = unpack(t, a, &sa, &ea, &ma);
    cb = unpack(t, b, &sb, &eb, &mb);
    if (ca == SF_INF)
        return cb == SF_INF && sa != sb ? QNAN(t) : a;
    if (cb == SF_INF)
        return b;
    if (ca == SF_ZERO)
        return cb == SF_ZERO ? (sa == sb ? a : 0) : b; /* (+0) + (-0) is +0 */
    if (cb == SF_ZERO)
        return a;
    if (ea < eb || (ea == eb && ma < mb)) {
        int ti = ea, ts = sa;
        u64 tm = ma;
        ea = eb, eb = ti;
        sa = sb, sb = ts;
        ma = mb, mb = tm;
    }
    mb = shr_sticky(mb, ea - eb);
    if (sa == sb) {
        ma += mb;
        if (ma >> 63) {
            ma = shr_sticky(ma, 1);
            ea++;
        }
    } else {
        ma -= mb;
        if (!ma)
            return 0; /* x - x is +0 */
        while (!(ma >> 62 & 1))
            ma <<= 1, ea--;
    }
    return pack(t, sa, ea, ma);
}

u64 sf_sub(u64 a, u64 b, int dbl)
{
    Fmt t = fmt_of(dbl);
    if (is_nan(t, a))
        return quiet(t, a);
    if (is_nan(t, b))
        return quiet(t, b); /* (the NaN's own sign, not the flipped one) */
    return sf_add(a, b ^ SIGNBIT(t), dbl);
}

/* the high 64 bits of a * b; *lo: whether the low 64 are not all zero */
static u64 mulhi(u64 a, u64 b, int *lo)
{
    u64 a0 = a & 0xffffffffUL, a1 = a >> 32, b0 = b & 0xffffffffUL, b1 = b >> 32;
    u64 p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    u64 mid = (p00 >> 32) + (p01 & 0xffffffffUL) + (p10 & 0xffffffffUL);
    *lo = (p00 & 0xffffffffUL) != 0 || (mid & 0xffffffffUL) != 0;
    return p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
}

u64 sf_mul(u64 a, u64 b, int dbl)
{
    Fmt t = fmt_of(dbl);
    int sa, sb, ea, eb, ca, cb, lo, e;
    u64 ma, mb, hi, sign;
    if (is_nan(t, a))
        return quiet(t, a);
    if (is_nan(t, b))
        return quiet(t, b);
    ca = unpack(t, a, &sa, &ea, &ma);
    cb = unpack(t, b, &sb, &eb, &mb);
    sign = sa != sb ? SIGNBIT(t) : 0;
    if (ca == SF_INF || cb == SF_INF)
        return ca == SF_ZERO || cb == SF_ZERO ? QNAN(t) : sign | INF(t);
    if (ca == SF_ZERO || cb == SF_ZERO)
        return sign;
    /* (ma / 2^62) * (2 mb / 2^63): the product's high word is the result over 2^61, in [2^61, 2^63) */
    hi = mulhi(ma, mb << 1, &lo);
    e = ea + eb - BIAS(t);
    if (hi >> 62 & 1)
        e++;
    else
        hi <<= 1;
    return pack(t, sign != 0, e, hi | (u64)lo);
}

u64 sf_div(u64 a, u64 b, int dbl)
{
    Fmt t = fmt_of(dbl);
    int sa, sb, ea, eb, ca, cb, e, k;
    u64 ma, mb, q = 0, sign;
    if (is_nan(t, a))
        return quiet(t, a);
    if (is_nan(t, b))
        return quiet(t, b);
    ca = unpack(t, a, &sa, &ea, &ma);
    cb = unpack(t, b, &sb, &eb, &mb);
    sign = sa != sb ? SIGNBIT(t) : 0;
    if (ca == SF_INF)
        return cb == SF_INF ? QNAN(t) : sign | INF(t);
    if (cb == SF_INF)
        return sign;
    if (cb == SF_ZERO)
        return ca == SF_ZERO ? QNAN(t) : sign | INF(t);
    if (ca == SF_ZERO)
        return sign;
    e = ea - eb + BIAS(t);
    if (ma < mb)
        ma <<= 1, e--; /* (bit 63 may be set now; the remainders below stay under 2 mb < 2^64) */
    for (k = 0; k < 63; k++) { /* 63 quotient bits, the first a 1 */
        q <<= 1;
        if (ma >= mb)
            ma -= mb, q |= 1;
        ma <<= 1;
    }
    return pack(t, sign != 0, e, q | (ma != 0));
}

/* -1, 0, 1: a below, equal to, above b (+0 equals -0); 2: unordered */
int sf_cmp(u64 a, u64 b, int dbl)
{
    Fmt t = fmt_of(dbl);
    u64 xa = a & ~SIGNBIT(t), xb = b & ~SIGNBIT(t);
    int sa = (a & SIGNBIT(t)) != 0, sb = (b & SIGNBIT(t)) != 0;
    if (xa > INF(t) || xb > INF(t))
        return 2;
    if (!xa && !xb)
        return 0;
    if (sa != sb)
        return sa ? -1 : 1;
    if (xa == xb)
        return 0;
    return (xa < xb) != sa ? -1 : 1;
}

u64 sf_widen(u64 x) /* binary32 to binary64: exact */
{
    Fmt f = fmt_of(0), d = fmt_of(1);
    int s, e, c;
    u64 m, sign;
    c = unpack(f, x, &s, &e, &m);
    sign = s ? SIGNBIT(d) : 0;
    if (c == SF_NAN)
        return sign | QNAN(d) | ((x & FRAC(f)) << 29);
    if (c == SF_INF)
        return sign | INF(d);
    if (c == SF_ZERO)
        return sign;
    return pack(d, s, e - BIAS(f) + BIAS(d), m);
}

u64 sf_narrow(u64 x) /* binary64 to binary32 */
{
    Fmt f = fmt_of(0), d = fmt_of(1);
    int s, e, c;
    u64 m, sign;
    c = unpack(d, x, &s, &e, &m);
    sign = s ? SIGNBIT(f) : 0;
    if (c == SF_NAN)
        return sign | QNAN(f) | ((x & FRAC(d)) >> 29);
    if (c == SF_INF)
        return sign | INF(f);
    if (c == SF_ZERO)
        return sign;
    return pack(f, s, e - BIAS(d) + BIAS(f), m);
}

u64 sf_from_u64(u64 v, int neg, int dbl) /* (-1)^neg * v */
{
    Fmt t = fmt_of(dbl);
    int e = BIAS(t) + 62;
    if (!v)
        return neg ? SIGNBIT(t) : 0;
    if (v >> 63) {
        v = shr_sticky(v, 1);
        e++;
    }
    while (!(v >> 62 & 1))
        v <<= 1, e--;
    return pack(t, neg, e, v);
}

u64 sf_from_i64(i64 v, int dbl)
{
    return v < 0 ? sf_from_u64((u64)0 - (u64)v, 1, dbl) : sf_from_u64((u64)v, 0, dbl);
}

/* the magnitude of x toward zero as an integer; 0 (and *mag unset) for a NaN, an infinity or 2^64 and above */
int sf_trunc_u64(u64 x, int dbl, u64 *mag)
{
    Fmt t = fmt_of(dbl);
    int s, e, c, k;
    u64 m;
    c = unpack(t, x, &s, &e, &m);
    if (c == SF_NAN || c == SF_INF)
        return 0;
    k = e - BIAS(t); /* |x| = (m / 2^62) * 2^k */
    if (c == SF_ZERO || k < 0) {
        *mag = 0;
        return 1;
    }
    if (k > 63)
        return 0;
    *mag = k >= 62 ? m << (k - 62) : m >> (62 - k);
    return 1;
}

/* m * 2^e2 for a nonzero m, rounded once: hexadecimal floating constants */
u64 sf_scale_u64(u64 m, int e2, int dbl)
{
    Fmt t = fmt_of(dbl);
    int e = 62;
    if (!m)
        return 0;
    if (m >> 63) {
        m = shr_sticky(m, 1);
        e++;
    }
    while (!(m >> 62 & 1))
        m <<= 1, e--;
    if (e2 > 100000)
        e2 = 100000;
    if (e2 < -100000)
        e2 = -100000;
    return pack(t, 0, e + e2 + BIAS(t), m);
}

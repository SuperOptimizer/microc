/* Kernels in line for the math library's fast paths (mathd.c, mathx.c; after mathimpl.h and mathtab.h). The kernels of
   mathimpl.h carry their results to about 2^-68 for the functions that need more than a double; a function that rounds
   once at the end needs 2^-62 or so, and these give that with less work and no calls. */
#ifndef MATHIN_H
#define MATHIN_H

/* x is positive and normal (not 0, negative, subnormal, infinite or NaN) */
#define LOG_NORMAL(ix) ((ix) - 0x0010000000000000UL < 0x7fe0000000000000UL)

/* p + e = a * b exactly, for |a|, |b| well inside the range (no overflow in the splitting): fma where the library is
   built for a processor that has it and in the device library (cuda/hw/mklib.sh: fma is __fma_rn there), otherwise
   Dekker's product (a call to fma costs more: every floating register that is live is saved around it) */
#if defined(__FMA__) || defined(__CUDACC__)
#define TWOPROD_IN(p, e, a, b) TWOPROD(p, e, a, b)
#else
#define TWOPROD_IN(p, e, a, b) do { double a_ = (a), b_ = (b), p_ = a_ * b_, ca_ = 0x1.0000002p27 * a_, cb_ = 0x1.0000002p27 * b_; \
        double ah_ = ca_ - (ca_ - a_), bh_ = cb_ - (cb_ - b_), al_ = a_ - ah_, bl_ = b_ - bh_; \
        (e) = ((ah_ * bh_ - p_) + ah_ * bl_ + al_ * bh_) + al_ * bl_; (p) = p_; } while (0)
#endif

/* log x = k ln 2 + hi + lo for x = u2d(ix) positive and normal, with a relative error near 2^-62 in hi + lo and
   |lo| a little over half a unit of hi; with kp the result is log z (x = 2^k z) and *kp = k, else log x.
   x = 2^k z with z in [0.70, 1.41), z = (1 + r) / c with 1/c from the table (21 bits, so r comes out exact as
   rh + rl), log z = log c + log(1 + r). log c is 42 bits and |r| < 2^-7.9, so log c + rh is exact as hi + its error
   whenever log c is not 0 (|log c| > 2^-6.9 then), and also when it is (c = 1, z near 1: hi = rh). The rest is small:
   -r^2/2 to a relative 2^-53 is 2^-62 of the result, and the series is cut after r^8 (r^9/9 < 2^-74). */
static inline double log_in(u64 ix, double *lo, int *kp)
{
    u64 tmp = ix - LOG_OFF, iz = ix - (tmp & 0xfff0000000000000UL);
    int k = (int)((i64)tmp >> 52);
    const double *t = __math_log_tab[(tmp >> 45) & 127];
    double zh = u2d(iz & ~0x7ffffffUL), zl = u2d(iz) - zh;
    double a = zh * t[0] - 1.0, b = zl * t[0]; /* both products are exact */
    double rh, rl, r2, t1, hi, kd = kp ? 0.0 : (double)k, p;
    TWOSUM(rh, rl, a, b);
    r2 = rh * rh;
    p = (0x1.5555555555555p-2 + r2 * (0x1.999999999999ap-3 + r2 * 0x1.2492492492492p-3)) +
        rh * (-0x1.0p-2 + r2 * (-0x1.5555555555555p-3 + r2 * -0x1.0p-3)); /* 1/3 - r/4 + ... - r^5/8 */
    t1 = kd * LN2_H42 + t[1]; /* exact */
    hi = t1 + rh;
    *lo = ((t1 - hi) + rh) + ((rl + (kd * LN2_L42 + t[2])) + ((rh * r2 * p - rh * rl) - 0.5 * r2));
    if (kp)
        *kp = k;
    return hi;
}

/* x = n pi/2 + (h + l), |h + l| <= pi/4 (about), for pi/4 < |x| < 2^20; returns n mod 4. __math_rem_pio2's
   three-part reduction in line (kd PIO2_1 and kd PIO2_2 are exact: 33-bit parts, kd below 2^20), and the call
   where the remainder is so small that three parts are not enough. */
static inline int rem_pio2_in(double x, double *rh, double *rl)
{
    double kd = (x * INVPIO2 + ROUNDER) - ROUNDER, a = x - kd * PIO2_1, s, e, h, l;
    TWOSUM(s, e, a, -(kd * PIO2_2));
    l = e - kd * PIO2_3;
    h = s + l;
    if (h < 0x1p-30 && h > -0x1p-30)
        return __math_rem_pio2(x, rh, rl);
    *rl = (s - h) + l;
    *rh = h;
    return (int)(long)kd & 3;
}
#define PIO2_IN_BITS 0x4130000000000000UL /* 2^20 */

/* (nh + nl) / (dh + dl) to a relative 2^-104 or so, for operands well inside the range (div_dd without fma) */
static inline double div_in(double nh, double nl, double dh, double dl)
{
    double q = nh / dh, p, e;
    TWOPROD_IN(p, e, q, dh);
    return q + (((nh - p) - e) + (nl - q * dl)) / dh;
}

#endif

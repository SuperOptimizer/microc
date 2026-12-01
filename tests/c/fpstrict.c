/* A function's floating-point mode is its own. The file is built in every mode of the suite, -O3 -ffast-math among them, and
   prints the same: the functions marked strict - by each spelling mcc takes - compute as IEEE says under any options, and
   where the options are fast-math (__FAST_MATH__) the unmarked ones are seen to be fast, so that a mark that was ignored,
   or one that never ended, would show. What is carried is never changed: a NaN or an infinity read by its bits is seen
   in fast code too. */
#include <fenv.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#if defined __FAST_MATH__ && __FINITE_MATH_ONLY__ != 1
#error __FAST_MATH__ without __FINITE_MATH_ONLY__
#endif
#ifndef __FINITE_MATH_ONLY__
#error no __FINITE_MATH_ONLY__
#endif

#define N 4096
static float xs[N];
static volatile float three = 3.0f, vzero = 0.0f;

static unsigned f2u(float f) { unsigned u; memcpy(&u, &f, 4); return u; }
static unsigned long d2u(double d) { unsigned long u; memcpy(&u, &d, 8); return u; }
static double u2d(unsigned long u) { double d; memcpy(&d, &u, 8); return d; }

/* the bodies, each to be compiled under one mode */
#define BODY_DIV3(name) int name(void) { int i, n = 0; for (i = 0; i < N; i++) n += xs[i] / 3.0f != xs[i] / three; return n; }
#define BODY_ZERO(name) unsigned name(float x) { return f2u(x + 0.0f); }
#define BODY_SUM(name) float name(void) { float s = 0; int i; for (i = 0; i < N; i++) s += xs[i]; return s; }
#define BODY_KAHAN(name) double name(const double *x, int n) { double s = 0, c = 0; int i; for (i = 0; i < n; i++) { double y = x[i] - c, t = s + y; c = (t - s) - y; s = t; } return s; }
#define BODY_R52(name) double name(double x) { return (x + 4503599627370496.0) - 4503599627370496.0; }
#define BODY_NAN(name) int name(double x) { return x != x; }
#define BODY_FMA(name) double name(double a, double b, double c) { return a * b + c; }

/* 1: as the options say */
static BODY_DIV3(div3_opt)
static BODY_ZERO(zero_opt)
static BODY_SUM(sum_opt)

/* 2: gcc's attribute */
#define STRICT __attribute__((optimize("no-fast-math")))
STRICT static BODY_DIV3(div3_attr)
STRICT static BODY_ZERO(zero_attr)
STRICT static BODY_SUM(sum_attr)
STRICT static BODY_KAHAN(kahan_attr)
STRICT static BODY_R52(r52_attr)
STRICT static BODY_NAN(nan_attr)
STRICT static BODY_FMA(fma_attr)
static BODY_DIV3(div3_after_attr)
/* (two strings in one attribute, as a library that wants both writes it) */
__attribute__((optimize("fp-contract=off", "no-fast-math"))) static BODY_FMA(fma_attr2)
__attribute__((optimize("fp-contract=off", "no-fast-math"))) static BODY_DIV3(div3_attr2)

/* 3: clang's and MSVC's pragma, pushed and popped */
#pragma float_control(precise, on, push)
static BODY_DIV3(div3_fc)
static BODY_ZERO(zero_fc)
static BODY_SUM(sum_fc)
static BODY_KAHAN(kahan_fc)
static BODY_R52(r52_fc)
static BODY_NAN(nan_fc)
static BODY_FMA(fma_fc)
#pragma float_control(pop)
static BODY_DIV3(div3_after_fc)

/* 4: gcc's pragma */
#pragma GCC push_options
#pragma GCC optimize("no-fast-math")
static BODY_DIV3(div3_gcc)
static BODY_ZERO(zero_gcc)
static BODY_SUM(sum_gcc)
static BODY_KAHAN(kahan_gcc)
static BODY_NAN(nan_gcc)
static BODY_FMA(fma_gcc)
#pragma GCC pop_options
static BODY_DIV3(div3_after_gcc)

/* 5: the standard's: contraction alone, and access to the floating-point environment */
#pragma STDC FP_CONTRACT OFF
static BODY_FMA(fma_std)
static BODY_DIV3(div3_nocontract) /* (still as the options say but for a * b + c) */
#pragma STDC FP_CONTRACT DEFAULT

#pragma STDC FENV_ACCESS ON
static double third_now(void) { return 1.0 / 3.0; } /* not done by the compiler: the mode in force when it runs decides */
static int two_modes(double a, double b)
{
    double lo, hi;
    fesetround(FE_DOWNWARD);
    lo = a / b;
    fesetround(FE_UPWARD);
    hi = a / b; /* not the quotient above again */
    fesetround(FE_TONEAREST);
    return hi > lo;
}
static BODY_DIV3(div3_fenv)
static BODY_SUM(sum_fenv)
#pragma STDC FENV_ACCESS OFF
static BODY_DIV3(div3_after_fenv)

/* 6: a pragma inside a body makes that whole function strict */
static int div3_inside(void)
{
    int i, n = 0;
#pragma float_control(precise, on, push)
    for (i = 0; i < N; i++)
        n += xs[i] / 3.0f != xs[i] / three;
#pragma float_control(pop)
    return n;
}
static BODY_DIV3(div3_after_inside)

/* a strict function called from one that is not keeps its own arithmetic */
STRICT static float s_div3(float x) { return x / 3.0f; }
static int call_strict(void) { int i, n = 0; for (i = 0; i < N; i++) n += s_div3(xs[i]) != xs[i] / three; return n; }

/* values are carried as they are in fast code: through a select, a return, an array and a call */
static double pick(int k, double a, double b) { return k ? a : b; }
static int is_nan_bits(double d) { return (d2u(d) & 0x7fffffffffffffffUL) > 0x7ff0000000000000UL; }
static int is_inf_bits(double d) { return (d2u(d) & 0x7fffffffffffffffUL) == 0x7ff0000000000000UL; }

int main(void)
{
    int i, bad = 0, fast = 0, vecsum;
    unsigned s = 12345;
    double ks[1025], want_sum = 0;
    volatile float seq = 0;
    volatile double a = 1.0 + 0x1p-30, b = 1.0 - 0x1p-30, c = -1.0, prod;
    volatile unsigned long nanb = 0x7ff8000000000000UL, infb = 0xfff0000000000000UL;
    volatile int one = 1, zero = 0;
#ifdef __FAST_MATH__
    fast = 1;
#endif
#define CHECK(c) do { if (!(c)) { printf("fail: %s\n", #c); bad++; } } while (0)
    for (i = 0; i < N; i++) {
        s = s * 1103515245u + 12345u;
        xs[i] = (float)((s >> 8) & 0xffff) + (float)(s >> 24) * 0x1p-8f + ((i & 15) == 3 ? 16777216.0f : 0.0f);
    }
    for (i = 0; i < N; i++)
        seq = seq + xs[i]; /* one at a time, in order */
    /* x / 3: every strict spelling divides; the options' functions multiply by a rounded third under fast-math (some
       quotients differ) and divide without it; the mode ends where each spelling says it does */
    CHECK(div3_attr() == 0 && div3_fc() == 0 && div3_gcc() == 0 && div3_fenv() == 0 && div3_inside() == 0 && call_strict() == 0);
    CHECK((div3_opt() != 0) == fast && (div3_after_attr() != 0) == fast && (div3_after_fc() != 0) == fast && (div3_after_gcc() != 0) == fast);
    CHECK((div3_after_fenv() != 0) == fast && (div3_after_inside() != 0) == fast && (div3_nocontract() != 0) == fast);
    /* -0 + 0 is +0; fast-math may leave x */
    CHECK(zero_attr(-vzero) == 0 && zero_fc(-vzero) == 0 && zero_gcc(-vzero) == 0);
    CHECK(zero_opt(-vzero) == (fast ? 0x80000000u : 0u));
    /* a sum in order; the options' sum may be taken in lanes under fast-math (where the target has vectors it is) */
    CHECK(sum_attr() == seq && sum_fc() == seq && sum_gcc() == seq && sum_fenv() == seq);
    vecsum = sum_opt() != seq;
    CHECK(!vecsum || fast);
    /* a compensated sum, a rounding by 2^52, NaN by comparison, a product that is rounded before the sum */
    ks[0] = 1.0;
    for (i = 1; i < 1025; i++)
        ks[i] = 0x1p-53;
    want_sum = 1.0 + 0x1p-43;
    CHECK(kahan_attr(ks, 1025) == want_sum && kahan_fc(ks, 1025) == want_sum && kahan_gcc(ks, 1025) == want_sum);
    CHECK(r52_attr(2.5) == 2.0 && r52_attr(3.5) == 4.0 && r52_fc(1.5) == 2.0 && r52_fc(0.5) == 0.0);
    CHECK(nan_attr(u2d(nanb)) && nan_fc(u2d(nanb)) && nan_gcc(u2d(nanb)) && !nan_attr(1.0) && !nan_fc(u2d(infb)));
    prod = a * b; /* 1 - 2^-60, rounded to 1 */
    CHECK(fma_attr(a, b, c) == prod + c && fma_fc(a, b, c) == prod + c && fma_gcc(a, b, c) == prod + c && fma_std(a, b, c) == prod + c);
    CHECK(prod + c == 0.0);
    CHECK(fma_attr2(a, b, c) == 0.0 && div3_attr2() == 0);
    /* the environment */
    fesetround(FE_UPWARD);
    CHECK(d2u(third_now()) == 0x3fd5555555555556UL);
    fesetround(FE_TONEAREST);
    CHECK(d2u(third_now()) == 0x3fd5555555555555UL);
    CHECK(two_modes(1.0, 3.0));
    /* carried values */
    CHECK(is_nan_bits(pick(one, u2d(nanb), 1.0)) && is_inf_bits(pick(zero, 1.0, u2d(infb))) && !is_nan_bits(pick(zero, u2d(nanb), 1.0)));
    ks[3] = u2d(nanb), ks[4] = u2d(infb);
    CHECK(is_nan_bits(ks[3 * one]) && is_inf_bits(ks[4 * one]) && d2u(ks[4 * one]) == infb && d2u(pick(one, ks[3], 0.0)) == nanb);
    CHECK(isnan(ks[3 * one]) && isinf(ks[4 * one]) && !isfinite(ks[3 * one]) && !isfinite(ks[4 * one]) && isfinite(ks[5 * one]) && signbit(ks[4 * one]));
    printf(bad ? "FAIL\n" : "ok\n");
    return bad;
}

/* gcc's builtins that <math.h> and much other code is written with, which mcc took for undeclared functions:
   __builtin_isnan, isinf, isfinite, isnormal, signbit, isinf_sign, fpclassify (of the operand's own type, or with
   f / l), isgreater ... isunordered; clrsb, parity, labs, [su](add|sub|mul)[l|ll]_overflow, (add|sub|mul)_overflow_p,
   classify_type, LINE / FILE / FUNCTION, trap, infl / huge_vall / nanl / nans, the mathematical library under
   its long double names (long double is double) and more of it and of <string.h> under __builtin_ names
   (gcc.c-torture execute: 20+ tests, ieee: 15). The expected output is gcc's. */
#include <stdio.h>
static int n;
static double once(double x) { n++; return x; }
struct S { int a; };
union U { int a; };
int main(void)
{
    volatile double vals[] = {0.0, -0.0, 1.5, -2.5, 1e-310, -1e-310, 2.2250738585072014e-308, __builtin_inf(), -__builtin_inf(), __builtin_nan(""), -__builtin_nan(""), 1e308};
    volatile float fv[] = {0.0f, -0.0f, 1.5f, 1e-40f, 1.17549435e-38f, 1e38f};
    volatile int iv[] = {0, 1, -1, 0x7fffffff, (int)0x80000000, 0x12345678, -256, 42};
    volatile long lv[] = {0, 1, -1, 0x7fffffffffffffffL, 0x123456789abL, -65536L};
    unsigned i, j;
    for (i = 0; i < sizeof vals / sizeof *vals; i++) {
        double d = vals[i];
        printf("%d%d%d%d%d%d %d %d |", __builtin_isnan(d), __builtin_isinf(d) != 0, __builtin_isfinite(d), __builtin_isnormal(d), __builtin_signbit(d) != 0, __builtin_finite(d) != 0,
               __builtin_isinf_sign(d), __builtin_fpclassify(10, 20, 30, 40, 50, d));
        printf(" %d%d%d", __builtin_isnanf((float)d) != 0, __builtin_isinfl(d) != 0, __builtin_signbitf((float)d) != 0);
        for (j = 0; j < 4; j++) {
            double y = vals[(i + j * 3) % 12];
            printf(" %d%d%d%d%d%d", __builtin_isgreater(d, y), __builtin_isgreaterequal(d, y), __builtin_isless(d, y), __builtin_islessequal(d, y), __builtin_islessgreater(d, y), __builtin_isunordered(d, y));
        }
        printf("\n");
    }
    for (i = 0; i < sizeof fv / sizeof *fv; i++) {
        float f = fv[i];
        printf("%d%d%d%d%d %d %d %d\n", __builtin_isnan(f), __builtin_isinf(f) != 0, __builtin_isfinite(f), __builtin_isnormal(f), __builtin_signbit(f) != 0, __builtin_fpclassify(1, 2, 3, 4, 5, f), __builtin_isless(f, 1), __builtin_isgreater(2, f));
    }
    i = (unsigned)(__builtin_isnan(once(1.0)) + 2 * __builtin_isless(once(1.0), once(2.0)));
    printf("%u %d\n", i, n);
    for (i = 0; i < sizeof iv / sizeof *iv; i++) {
        int a = iv[i], b = iv[(i + 3) % 8], r, r2;
        long lr;
        printf("%d %d | %d %d %d | %d %d %d |", __builtin_clrsb(a), __builtin_parity(a), __builtin_add_overflow_p(a, b, (int)0), __builtin_mul_overflow_p(a, b, (short)0), __builtin_sub_overflow_p(a, b, (unsigned)0),
               __builtin_sadd_overflow(a, b, &r), __builtin_smul_overflow(a, b, &r2), __builtin_ssubl_overflow(a, b, &lr));
        printf(" %u %u %ld\n", (unsigned)r, (unsigned)r2, lr);
    }
    for (i = 0; i < sizeof lv / sizeof *lv; i++) {
        long a = lv[i];
        unsigned long ur;
        printf("%d %d %d %ld %lld %d\n", __builtin_clrsbl(a), __builtin_clrsbll(a), __builtin_parityl(a), __builtin_labs(a), __builtin_llabs(a), __builtin_umull_overflow(a, 3, &ur));
    }
    printf("%d %d %d %d %d %d %d %d\n", __builtin_classify_type(1), __builtin_classify_type(1.0), __builtin_classify_type("a"), __builtin_classify_type((struct S){1}), __builtin_classify_type((union U){1}),
           __builtin_classify_type(main), __builtin_classify_type((char)1), __builtin_classify_type(1.0f));
    printf("%g %g %g %g %g %g %g\n", (double)__builtin_infl(), (double)__builtin_huge_vall(), (double)__builtin_fabsl(-2.0), (double)__builtin_copysignl(3.0, -1.0), (double)__builtin_sqrtl(16.0), __builtin_ldexp(1.5, 4), (double)__builtin_scalbnf(1.5f, 2));
    { int ex; double ip; double fr = __builtin_frexp(48.0, &ex); double m = __builtin_modf(3.25, &ip); printf("%g %d %g %g %ld %ld %d %g\n", fr, ex, m, ip, __builtin_lrint(2.5), (long)__builtin_llround(2.5), __builtin_ilogb(1024.0), (double)__builtin_ceill(1.2)); }
    printf("%d %s %s %d\n", __builtin_LINE(), __builtin_FUNCTION(), __builtin_FILE()[0] ? "file" : "", __builtin_isnan(__builtin_nanl("")) + __builtin_isnan(__builtin_nans("")));
    { char buf[8]; char *e = __builtin_stpcpy(buf, "abc"); printf("%d %s %d\n", (int)(e - buf), (char *)__builtin_index(buf, 'b'), __builtin_toupper('a')); }
    if (iv[0]) __builtin_trap();
    return 0;
}

/* <tgmath.h> (C99 7.22) for the Linux C library: it had none (gcc.dg c99-tgmath-1.c to -4.c). The expected
   output is glibc's with gcc. */
#include <stdio.h>
#include <tgmath.h>
#define K(e) (int)sizeof(e)
int main(void)
{
    float f = 2.0f; double d = 2.0; long double l = 2.0L; int i = 2;
    double complex z = __builtin_complex(0.0, 3.141592653589793);
    volatile double sink = 0;
    printf("%d%d%d%d %d%d%d %d%d\n", K(sin(f)), K(sin(d)), K(sqrt(i)), K(pow(f, f)), K(pow(f, d)), K(pow(f, i)), K(fabs(f)), K(ldexp(f, 2)), K(fma(f, f, f)));
    printf("%.3f %.3f %.3f %.3f %ld %d\n", sqrt(f), pow(d, 10), hypot(3, 4), (double)cbrt(27.0f), lround(2.5f), ilogb(1024.0));
    printf("%.3f %.3f %.3f\n", creal(exp(z)), fabs(__builtin_complex(3.0, 4.0)), creal(sqrt(__builtin_complex(-4.0, 0.0))) + cimag(sqrt(__builtin_complex(-4.0, 0.0))));
#define U1(fn) sink += fn(f) + fn(d) + fn(l) + fn(i);
    U1(acos) U1(asin) U1(atan) U1(acosh) U1(asinh) U1(atanh) U1(cos) U1(sin) U1(tan) U1(cosh) U1(sinh) U1(tanh) U1(exp) U1(log)
    U1(sqrt) U1(fabs) U1(cbrt) U1(ceil) U1(erf) U1(erfc) U1(exp2) U1(expm1) U1(floor) U1(lgamma) U1(log10) U1(log1p) U1(log2)
    U1(logb) U1(nearbyint) U1(rint) U1(round) U1(tgamma) U1(trunc) U1(ilogb) U1(lrint) U1(llrint) U1(lround) U1(llround)
#define U2(fn) sink += fn(f, f) + fn(d, f) + fn(l, i) + fn(i, i);
    U2(atan2) U2(pow) U2(copysign) U2(fdim) U2(fmax) U2(fmin) U2(fmod) U2(hypot) U2(nextafter) U2(remainder)
    { int e; sink += frexp(f, &e) + frexp(l, &e) + ldexp(d, 3) + scalbn(f, 2) + scalbln(l, 2L) + fma(l, d, f) + remquo(f, d, &e); }
    return sink != sink ? 0 : 0;
}

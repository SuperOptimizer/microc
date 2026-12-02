/* fma () and fmaf (): x * y + z rounded once. With FMA (-mfma, -march=x86-64-v3 or native) the call is the vfmadd
   instruction in line (x64.c sel_math; MCC_NOFMACALL=1 keeps the call), otherwise the C library's fma. Products
   whose unrounded value differs from the rounded one, a loop carrying the result, and the result used again. */
#include <math.h>
#include <stdio.h>
__attribute__((noinline)) static double fd(double a, double b, double c) { return fma(a, b, c); }
__attribute__((noinline)) static float ff(float a, float b, float c) { return fmaf(a, b, c); }
__attribute__((noinline)) static double fd2(double a, double b, double c) { return fma(a, b, c) * a + fma(c, c, b); }
int main(void)
{
    volatile double a = 1.0 + 0x1p-30, b = 1.0 - 0x1p-30, c = -1.0;
    volatile float af = 1.0f + 0x1p-13f, bf = 1.0f - 0x1p-13f, cf = -1.0f;
    double s = 0;
    float sf = 0;
    for (int i = 0; i < 1000; i++) {
        s = fma(s, 0.5, (double)i);
        sf = fmaf(sf, 0.5f, (float)i);
    }
    printf("%a %a\n", fd(a, b, c), (double)ff(af, bf, cf));
    printf("%.17g %.9g %g\n", s, (double)sf, fd2(2, 3, 4));
    printf("%a\n", fd(0x1.fffffffffffffp1023, 2.0, -0x1.fffffffffffffp1023));
    return 0;
}

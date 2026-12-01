/* Floating-point constants the compiler computes: ties, subnormals, overflow, the largest integers, NaNs made and carried,
   hexadecimal constants with more digits than fit. Printed as bits: what gcc's and clang's constant arithmetic gives (IEEE,
   round to nearest even), whatever compiler built this one and with whatever options (src/sf.c). */
#include <stdio.h>
#include <string.h>
double a = 1e308 * 10, b = 0.0 / 0.0, c = -(0.0), d = 5e-324 / 2, e = 0x1p-1074, f = 0x1.fffffffffffff8p0, g = 0x0.0000000000001p-1022, h = 1.0 / 3;
float fa = 1e38f * 10, fb = 16777217.0, fc = 1e-45f / 2, fd = 0x1.fffffep127f + 0x1p103f, fe = (float)1e-320, ff = 3.0f / 7.0f, fg = 0x1.000001p0f, fh = 0x1.0000010000001p0f;
long la = (long)-9.2e18, lb = (long)9e18f; unsigned long ua = (unsigned long)1.8e19; int ia = (int)-0.99, cmp1 = (0.0/0.0) != (0.0/0.0), cmp2 = -0.0 == 0.0, cmp3 = 1e300*1e300 > 1e308;
double conv = (double)18446744073709551615UL, conv2 = (double)-9223372036854775807L; float conv3 = (float)18446744073709551615UL, conv4 = 0x7fffffbfffffffff;
float t1 = 4.35f, t2 = 1.1f, t3 = 0.1f + 0.2f; double t4 = 0.1 + 0.2, t5 = 1e23, t6 = 9007199254740993.0, t7 = 2.5 * 0.2 - 0.5;
double nanop = __builtin_nan("") + 1.0, infm = __builtin_inf() - __builtin_inf(), hv = __builtin_huge_val(), nn = -__builtin_nan(""), inff = -__builtin_inf();
float divv(float x) { return x / 8.0f + x / 3.0f; }
static unsigned long D(double x) { unsigned long u; memcpy(&u, &x, 8); return u; }
static unsigned F(float x) { unsigned u; memcpy(&u, &x, 4); return u; }
int main(void)
{
    double ds[] = {a, b, c, d, e, f, g, h, conv, conv2, t4, t5, t6, t7, nanop, infm, hv, nn, inff};
    float fs[] = {fa, fb, fc, fd, fe, ff, fg, fh, conv3, conv4, t1, t2, t3};
    unsigned i;
    for (i = 0; i < sizeof ds / sizeof *ds; i++) printf("d%u %016lx\n", i, D(ds[i]));
    for (i = 0; i < sizeof fs / sizeof *fs; i++) printf("f%u %08x\n", i, F(fs[i]));
    printf("%ld %ld %lu %d %d %d %d\n", la, lb, ua, ia, cmp1, cmp2, cmp3);
    return 0;
}

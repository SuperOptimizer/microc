/* gcc's spellings __complex__, __complex, __real, __imag (execute/20020227-1.c, complex-1.c ...: "type specifier
   missing"), -pedantic and -pedantic-errors taken (232 tests of gcc.dg name them), and __builtin_issignaling,
   __builtin_iseqsig. The expected output is gcc's. */
#include <stdio.h>
#include <string.h>
typedef __complex__ float cf;
struct x { char c; cf f; } __attribute__((__packed__));
__complex double g(__complex__ double a) { __real a += 1; __imag__ a *= 2; return a; }
int main(void)
{
    struct x s;
    __complex__ double z;
    double sn, qn = __builtin_nan("");
    float sf;
    unsigned long sb = 0x7ff4000000000000UL;
    unsigned fb = 0x7fa00000u;
    memcpy(&sn, &sb, 8);
    memcpy(&sf, &fb, 4);
    __real__ s.f = 1.5f; __imag s.f = 2.5f;
    __real__ z = 3; __imag__ z = 4;
    z = g(z);
    printf("%g %g %g %g %d\n", (double)__real__ s.f, (double)__imag__ s.f, __real z, __imag z, (int)sizeof s);
    printf("%d %d %d %d %d %d %d\n", __builtin_issignaling(sn), __builtin_issignaling(qn), __builtin_issignaling(1.0), __builtin_issignaling(sf),
           __builtin_issignaling(__builtin_inff()), __builtin_iseqsig(1.0, 1.0f), __builtin_iseqsig(qn, qn));
    return 0;
}

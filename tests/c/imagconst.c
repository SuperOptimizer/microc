/* GNU imaginary constants (1.0i, 3.0j, 2.2if, 1.5fi: gcc.c-torture execute/complex-7.c, pr49644.c: "invalid floating
   constant"); and a string that is too long for its array is dropped at the array's end with a warning, as gcc
   and clang do, not refused (execute/pr86714.c, chibicc test/initializer.c). The expected output is gcc's. */
#include <stdio.h>
int main(void)
{
    _Complex double z = 1.0 + 2.0i, w = 3.0j, v;
    _Complex float c = 2.2if, d = 1.5fi + 1;
    v = z * w + 0x1p1i;
    printf("%g %g %g %g %g %g %g %g\n", __real__ z, __imag__ z, __real__ v, __imag__ v, (double)__real__ c, (double)__imag__ c, (double)__real__ d, (double)__imag__ d);
    printf("%d %d\n", (int)sizeof(1.0i), (int)sizeof(1.0fi));
    { char g[3] = "foobar"; const char a2[2][3] = { "1234", "xyz" }; printf("%c%c%c %c%c%c%c\n", g[0], g[1], g[2], a2[0][0], a2[0][2], a2[1][0], a2[1][2]); }
    return 0;
}

/* x86-64: a vector of 16 bytes is at a multiple of 16 among the arguments on the stack whatever alignment its
   type says: a type like <immintrin.h>'s __m128_u (aligned(1)) was written and read 8 bytes apart when an odd
   number of words came before it (gcc.dg/torture/pr35771-1.c, -2.c at -O1 and up; "0 0 1 2" below). */
#include <stdio.h>
#include <string.h>
typedef float V __attribute__((__vector_size__(16)));
typedef V __attribute__((aligned(1))) U;
__attribute__((noinline)) V foo(V a1, V a2, V a3, V a4, V a5, V a6, V a7, V a8, int b1, int b2, int b3, int b4, int b5, int b6, int b7, V y) { return y; }
__attribute__((noinline)) V fou(V a1, V a2, V a3, V a4, V a5, V a6, V a7, V a8, int b1, int b2, int b3, int b4, int b5, int b6, int b7, U y) { return y; }
__attribute__((noinline)) V fo2(V a1, V a2, V a3, V a4, V a5, V a6, V a7, V a8, V y, int b7) { return y + (float)b7; }
int main(void)
{
    V y = {1, 2, 3, 4}, z = {0}, r;
    U x;
    x = y;
    r = foo(z, z, z, z, z, z, z, z, 1, 2, 3, 4, 5, 6, -1, y);
    printf("%g %g %g %g\n", r[0], r[1], r[2], r[3]);
    r = fou(z, z, z, z, z, z, z, z, 1, 2, 3, 4, 5, 6, -1, x);
    printf("%g %g %g %g\n", r[0], r[1], r[2], r[3]);
    r = fo2(z, z, z, z, z, z, z, z, y, 1);
    printf("%g %g %g %g\n", r[0], r[1], r[2], r[3]);
    return 0;
}

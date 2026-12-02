/* "*pi = 1; *pl = 0; return *(char *)pi;": the store through the long * is no store to an int, so the int is still
   known to be 1 after it; but the char that is read next may be of either, and when the two pointers are one place
   it is the long's 0. The known constant was read back a byte at a time whatever the type of the load (wrong code
   at -O1 and up: gcc.dg/torture pr70484.c). */
#include <stdio.h>
#include <string.h>
__attribute__((noinline)) static int f(int *pi, long *pl)
{
    *pi = 1;
    *pl = 0;
    return *(char *)pi;
}
__attribute__((noinline)) static int g(short *ps, int *pi, int n)
{
    int k, s = 0;
    *ps = 0x0101;
    for (k = 0; k < n; k++) {
        *pi = k << 8;
        s += *(unsigned char *)ps + ((unsigned char *)ps)[1];
    }
    return s;
}
__attribute__((noinline)) static int h(int *pi, float *pf)
{
    unsigned char b[4];
    *pi = 0x01020304;
    *pf = 0.0f;
    memcpy(b, pi, 4);
    return b[0] + b[1] + b[2] + b[3];
}
struct two { float a, b; };
__attribute__((noinline)) static int h2(long *pl, struct two *pt)
{
    unsigned char b[8];
    struct two z = {0.0f, 0.0f};
    *pl = 0x0102030405060708L;
    *pt = z;
    memcpy(b, pl, 8);
    return b[0] + b[3] + b[7];
}
__attribute__((noinline)) static int h3(int *pi, float *pf)
{
    unsigned char b[3];
    *pi = 0x01020304;
    *pf = 0.0f;
    memcpy(b, pi, 3);
    return b[0] + b[1] + b[2];
}
int main(void)
{
    union { long l; struct two t; } u;
    union { long l; int i; short s; float f; } a;
    int x = 5;
    long y = 6;
    printf("%d %d %d %d\n", f(&a.i, &a.l), f(&x, &y), g(&a.s, &a.i, 4), h(&a.i, &a.f));
    printf("%d %d\n", h2(&u.l, &u.t), h3(&a.i, &a.f));
    return 0;
}

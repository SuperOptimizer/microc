/* iv_widen: a sign extension carried through int sums and products that did not wrap (IF_NSW), and not through
   those that may: unsigned arithmetic, shifts the program wrote, values converted from long */
#include <stdio.h>
#include <string.h>
#define KC 37
__attribute__((noinline)) static void pack(float *pb, const float *b, int n, int kc, int k)
{
    for (int jj = 0; jj < n; jj++)
        memcpy(pb + (jj * kc + k) * 4, b + 4 * jj, 16);
}
__attribute__((noinline)) static long neg(const signed char *p, int n, int m, int o)
{
    long s = 0;
    for (int i = 0; i < n; i++)
        s += p[(i - o) * m + 3 * i - 7] * (long)(i * m - o); /* negative indices and products */
    return s;
}
__attribute__((noinline)) static unsigned long uns(const unsigned char *p, int n, unsigned m)
{
    unsigned long s = 0;
    for (int i = 0; i < n; i++)
        s += p[(int)((unsigned)i * m) & 255] + (unsigned long)(long)(int)((unsigned)i * m + 0x7ffffff0u); /* wraps: stays 32 bits */
    return s;
}
__attribute__((noinline)) static long shl(int n, int sh)
{
    long s = 0;
    for (int i = 0; i < n; i++)
        s += (long)(int)((unsigned)(i + 0x3ffffff0) << 1) + (long)((i << sh) + i); /* the first wraps */
    return s;
}
__attribute__((noinline)) static long down(const int *a, int n, int w)
{
    long s = 0;
    for (int i = n - 1; i >= 0; i--)
        for (int j = w; j-- > 0;)
            s += a[i * w + j] * (long)(j - i * 2);
    return s;
}
__attribute__((noinline)) static long leaf(const int *a, int n, const int *idx)
{
    long s = 0;
    for (int i = 0; i < n; i++)
        s += a[idx[i] * 2 + i] + a[(idx[i] + i) * 2 - idx[i]]; /* values made in the loop among the operands */
    return s;
}
int main(void)
{
    static float b[64], pb[4 * (15 * KC + 8)];
    static signed char sc[4096];
    static unsigned char uc[256];
    static int a[600], idx[100];
    int i;
    double t = 0;
    for (i = 0; i < 64; i++) b[i] = (float)(i * 3 + 1);
    for (i = 0; i < 4096; i++) sc[i] = (signed char)(i * 7 + (i >> 3));
    for (i = 0; i < 256; i++) uc[i] = (unsigned char)(i * 13 + 5);
    for (i = 0; i < 600; i++) a[i] = i * 31 - 4000;
    for (i = 0; i < 100; i++) idx[i] = (i * 7) % 100;
    pack(pb, b, 16, KC, 5);
    for (i = 0; i < (int)(sizeof pb / sizeof pb[0]); i++) t += pb[i] * (double)(i % 11);
    printf("%g\n", t);
    printf("%ld\n", neg(sc + 2048, 40, -9, 20));
    printf("%lu\n", uns(uc, 3000, 0x01000193u));
    printf("%ld\n", shl(100, 3));
    printf("%ld\n", down(a, 20, 30));
    printf("%ld\n", leaf(a, 100, idx));
    return 0;
}

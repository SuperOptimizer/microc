/* iv_reduce: the part of a scaled address that is fixed for the loop taken out of it (G[i * n + j]: G + (i * n << 2)
   in front of the loop over j), counters that start elsewhere than 0 and go down; x64.c br_back: the way back of
   a loop as its one conditional branch */
#include <stdio.h>
#include <stdlib.h>
__attribute__((noinline)) static double rows(const float *G, const double *x, double *y, int n, int pass, double lm)
{
    double nn = 0;
    for (int i = 0; i < n; i++) {
        double a = 0;
        for (int j = 0; j < n; j++)
            a += (double)G[(size_t)i * n + j] * x[j];
        y[i] = pass ? lm * x[i] - a : a;
        nn += y[i] * y[i];
    }
    return nn;
}
__attribute__((noinline)) static long from(const int *a, long off, long lo, long hi, long w)
{
    long s = 0;
    for (long r = 1; r < 4; r++)
        for (long j = lo; j < hi; j++)
            s += a[r * w + j + off] * (j - r); /* first value lo, two fixed parts */
    return s;
}
__attribute__((noinline)) static unsigned long down(const short *a, long w, long h, long o)
{
    unsigned long s = 0;
    for (long i = h - 1; i >= 0; i--)
        for (long j = w; j-- > 0;)
            s = s * 3 + (unsigned long)a[i * w + o + j];
    return s;
}
__attribute__((noinline)) static unsigned long bytes(const unsigned char *p, unsigned long base, unsigned long off, int n)
{
    unsigned long s = 0;
    for (int i = 0; i < n; i += 3)
        s += p[base + off + i] ^ (s << 1); /* factor 1 */
    return s;
}
__attribute__((noinline)) static long two(const long *a, long u, long v, int n)
{
    long s = 0;
    for (int i = 2; i < n; i++) {
        s += a[u + v + i] - a[u + v + i - 2]; /* the fields of one sum */
        if (s & 1)
            s += a[(u - v) + i * 2];
    }
    return s;
}
int main(void)
{
    enum { N = 37 };
    static float G[N * N];
    static double x[N], y[N];
    static int ia[400];
    static short sa[300];
    static unsigned char uc[500];
    static long la[300];
    int i;
    for (i = 0; i < N * N; i++) G[i] = (float)((i * 31) % 17) / 16 - 0.5f;
    for (i = 0; i < N; i++) x[i] = 1.0 + (i % 5) * 0.125;
    for (i = 0; i < 400; i++) ia[i] = i * 7 - 1000;
    for (i = 0; i < 300; i++) sa[i] = (short)(i * 113 - 9000), la[i] = (long)i * i - 77 * i;
    for (i = 0; i < 500; i++) uc[i] = (unsigned char)(i * 29 + 3);
    printf("%.3f %.3f\n", rows(G, x, y, N, 0, 0), rows(G, x, y, N, 1, 2.5));
    printf("%ld\n", from(ia + 50, -20, -30, 40, 77));
    printf("%lu\n", down(sa, 13, 11, 100));
    printf("%lu\n", bytes(uc, 100, 60, 300));
    printf("%ld\n", two(la + 100, 30, 20, 60));
    return 0;
}

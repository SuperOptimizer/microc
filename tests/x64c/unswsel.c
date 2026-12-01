/* Loops that choose between two values on something the loop does not change (a flag, a pointer that may be null):
   on x86-64 at -O2 and above the loop is made twice and each copy keeps its own arm (opt.c unswitch, which counts
   such a choice as it counts branches). The flag as it is and negated, both arms computed from the loop's values,
   the choice on the way of a running sum, a running maximum and a product, two flags in one loop, nested loops with
   the flag tested in the inner one, values read after the loop, floats and integers. Whole numbers small enough
   that every result is exact. The expected output is what gcc -O1 prints for this file. */
#include <math.h>
#include <stdio.h>
#include <stddef.h>

/* the shape of ultra's emul2.c box(): a separable sum or maximum along one axis, the index clamped */
__attribute__((noinline)) static void box(const float *a, float *b, int m, int r, int mx)
{
    for (int i = 0; i < m; i++) {
        float o = 0;
        for (int d = -r; d <= r; d++) {
            const int e = i + d < 0 ? 0 : i + d >= m ? m - 1 : i + d;
            const float v = a[e];
            o = mx ? fmaxf(o, v) : o + v;
        }
        b[i] = o;
    }
}

__attribute__((noinline)) static long isum(const int *a, int n, int neg, const int *lut)
{
    long s = 0;
    for (int i = 0; i < n; i++) {
        const int x = lut ? lut[a[i] & 7] : a[i] * 3;
        s += !neg ? x : -x;
    }
    return s;
}

__attribute__((noinline)) static double two(const double *a, int n, int f1, int f2, double *last)
{
    double s = 1, t = 0;
    for (int i = 0; i < n; i++) {
        s = f1 ? s + a[i] : s * (a[i] > 0 ? 2 : 1);
        t = f2 ? t - a[i] : t + s;
    }
    *last = t;
    return s;
}

__attribute__((noinline)) static int nest(int *g, int w, int h, int flip, int scale)
{
    int mxv = -1000, y, x = 0;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            const int v = g[y * w + x];
            const int u = flip ? v ^ 5 : v + y;
            g[y * w + x] = scale ? u * scale : u;
            mxv = u > mxv ? u : mxv;
        }
    return mxv * 100 + y + x;
}

/* the value chosen is what the loop counts by; the flag is read from memory before the loop */
__attribute__((noinline)) static unsigned stride(const unsigned char *p, int n, const int *wide)
{
    unsigned h = 17;
    const int w = *wide;
    for (int i = 0; i < n; i += w ? 2 : 1)
        h = h * 31 + (w ? (unsigned)(p[i] | p[i + 1] << 8) : p[i]);
    return h;
}

int main(void)
{
    static float fa[40], fb[40];
    static int ia[64], g[12 * 9], lut[8] = {5, -3, 7, 1, 0, -6, 2, 9};
    static double da[33];
    static unsigned char bytes[66];
    double last;
    int k, wide;
    for (k = 0; k < 40; k++) fa[k] = (float)(k * 7 % 11 - 5);
    for (k = 0; k < 64; k++) ia[k] = k * 13 % 29 - 14;
    for (k = 0; k < 33; k++) da[k] = (double)(k * 5 % 9 - 4);
    for (k = 0; k < 66; k++) bytes[k] = (unsigned char)(k * 37 + 11);
    for (int mx = 0; mx < 2; mx++)
        for (int r = 0; r < 4; r += 3) {
            box(fa, fb, 40, r, mx);
            printf("box %d %d:", mx, r);
            for (k = 0; k < 40; k += 3) printf(" %g", fb[k]);
            printf("\n");
        }
    for (int neg = 0; neg < 2; neg++)
        printf("isum %d: %ld %ld %ld\n", neg, isum(ia, 64, neg, NULL), isum(ia, 64, neg, lut), isum(ia, 0, neg, lut));
    for (int f1 = 0; f1 < 2; f1++)
        for (int f2 = 0; f2 < 2; f2++) {
            const double s = two(da, 33, f1, f2, &last);
            printf("two %d %d: %g %g\n", f1, f2, s, last);
        }
    for (int flip = 0; flip < 2; flip++)
        for (int scale = 0; scale < 3; scale += 2) {
            for (k = 0; k < 12 * 9; k++) g[k] = k * 7 % 31 - 15;
            printf("nest %d %d: %d", flip, scale, nest(g, 12, 9, flip, scale));
            for (k = 0; k < 12 * 9; k += 17) printf(" %d", g[k]);
            printf("\n");
        }
    for (wide = 0; wide < 2; wide++)
        printf("stride %d: %u %u\n", wide, stride(bytes, 64, &wide), stride(bytes, 0, &wide));
    return 0;
}

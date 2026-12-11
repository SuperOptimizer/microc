/* tests/perf.sh: each function has one slower path that -Rperf must name (REMARK lines: function, category) */
#include <stdio.h>
#include <stdlib.h>

void sink(int *p);
extern volatile int vsink;

/* REMARK divloop div-in-loop */
int divloop(int *a, int n, int d)
{
    int i, s = 0;
    for (i = 0; i < n; i++)
        s += a[i] / d;
    return s;
}

/* REMARK fdivloop fdiv-in-loop */
void fdivloop(float *a, int n, float d)
{
    int i;
    for (i = 0; i < n; i++)
        a[i] = a[i] / d;
}

__attribute__((noinline)) static int big(int x)
{
    int k, r = x;
    for (k = 0; k < 3; k++) {
        r = r * 31 + (r >> 3);
        r ^= r << 7;
        r += k * x;
        if (r & 1)
            r = r * 17 + 5;
        else
            r = r / 3 + 11;
        r ^= r >> 11;
        r += r * 5;
        r -= x;
        r ^= 0x5bd1e995;
        r = r * 7 + (r >> 13);
        r = r * 11 + (r >> 5);
        r ^= r * 3;
        r += (r >> 2) * 9;
        r = r * 19 + (r >> 17);
    }
    return r;
}

/* REMARK callloop not-inlined */
int callloop(int *a, int n)
{
    int i, s = 0;
    for (i = 0; i < n; i++)
        s += big(a[i]);
    return s;
}

/* REMARK addrloop local-in-memory */
int addrloop(int n)
{
    int i, acc = 0;
    sink(&acc);
    for (i = 0; i < n; i++)
        acc += i;
    return acc;
}

/* REMARK fsum not-vectorized */
float fsum(const float *a, int n)
{
    int i;
    float s = 0;
    for (i = 0; i < n; i++)
        s += a[i];
    return s;
}

/* REMARK clean - */
int clean(const int *a, int n)
{
    int i, s = 0;
    for (i = 0; i < n; i++)
        s += a[i] >> 2;
    return s;
}

/* REMARK spilly spill */
void spilly(double *o, const double *a, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        double x0 = a[i], x1 = a[i + n], x2 = a[i + 2 * n], x3 = a[i + 3 * n], x4 = a[i + 4 * n], x5 = a[i + 5 * n];
        double x6 = a[i + 6 * n], x7 = a[i + 7 * n], x8 = a[i + 8 * n], x9 = a[i + 9 * n], y0 = a[i + 10 * n];
        double y1 = a[i + 11 * n], y2 = a[i + 12 * n], y3 = a[i + 13 * n], y4 = a[i + 14 * n], y5 = a[i + 15 * n];
        double y6 = a[i + 16 * n], y7 = a[i + 17 * n];
        vsink = (int)x0;
        o[i] = x0 * x1 + x2 * x3 + x4 * x5 + x6 * x7 + x8 * x9 + y0 * y1 + y2 * y3 + y4 * y5 + y6 * y7 +
               x0 * y7 + x1 * y6 + x2 * y5 + x3 * y4 + x4 * y3 + x5 * y2 + x6 * y1 + x7 * y0 + x8 * x9;
        o[i + n] = x0 + x1 + x2 + x3 + x4 + x5 + x6 + x7 + x8 + x9 + y0 + y1 + y2 + y3 + y4 + y5 + y6 + y7;
        o[i + 2 * n] = x0 - x1 - x2 - x3 - x4 - x5 - x6 - x7 - x8 - x9 - y0 - y1 - y2 - y3 - y4 - y5 - y6 - y7;
    }
}

/* Locals aligned above 16 (an __m256 / _Alignas(64) array): the frame is realigned, and the stack arguments,
   varargs, spills and callee-saved registers still work around it. */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>

typedef float v8f __attribute__((vector_size(32)));

static int bad;

static void check(const void *p, unsigned a, const char *what)
{
    if ((uintptr_t)p % a) {
        printf("%s: %p not %u-aligned\n", what, p, a);
        bad++;
    }
}

__attribute__((noinline)) static float sum8(v8f *v)
{
    float s = 0;
    for (int i = 0; i < 8; i++)
        s += (*v)[i];
    return s;
}

/* stack arguments (past the six in registers) read from rbp while the locals are below an aligned rsp */
__attribute__((noinline)) static long many(long a, long b, long c, long d, long e, long f, long g, long h, int depth)
{
    _Alignas(32) float buf[24];
    v8f v[3];
    long t = 0;
    check(buf, 32, "buf");
    check(v, 32, "v");
    for (int i = 0; i < 24; i++)
        buf[i] = (float)(i + depth);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 8; j++)
            v[i][j] = buf[8 * i + j];
    for (int i = 0; i < 3; i++)
        t += (long)sum8(&v[i]);
    if (depth > 0)
        t += many(b, c, d, e, f, g, h, a, depth - 1); /* each depth shifts rsp by another odd amount of the caller's */
    return t + a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f + 7 * g + 8 * h;
}

__attribute__((noinline)) static int vsum(int n, ...)
{
    _Alignas(64) int big[16];
    va_list ap;
    int s = 0;
    check(big, 64, "big");
    va_start(ap, n);
    for (int i = 0; i < n; i++)
        big[i] = va_arg(ap, int);
    va_end(ap);
    for (int i = 0; i < n; i++)
        s += big[i] * (i + 1);
    return s;
}

/* many values alive across a call: callee-saved registers and spills next to a 64-byte-aligned slot */
__attribute__((noinline)) static long pressure(long x)
{
    _Alignas(64) char blk[100];
    long a = x * 3, b = x * 5, c = x * 7, d = x * 11, e = x * 13, f = x * 17, g = x * 19, h = x * 23;
    check(blk, 64, "blk");
    for (int i = 0; i < 100; i++)
        blk[i] = (char)(i ^ x);
    long r = vsum(4, (int)a, (int)b, (int)c, (int)d);
    for (int i = 0; i < 100; i++)
        r += blk[i];
    return r + a + b + c + d + e + f + g + h;
}

__attribute__((noinline)) static void odd(int k)
{
    char pad[k % 3 == 0 ? 8 : 24]; /* a VLA here: its own frame is not realigned, the callee's is */
    pad[0] = (char)k;
    printf("pressure %d %ld\n", k, pressure(k + pad[0]));
}

int main(void)
{
    printf("many %ld\n", many(1, 2, 3, 4, 5, 6, 7, 8, 5));
    printf("vsum %d\n", vsum(5, 1, 2, 3, 4, 5));
    for (int k = 0; k < 3; k++)
        odd(k);
    printf("bad %d\n", bad);
    return 0;
}

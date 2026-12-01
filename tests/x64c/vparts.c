/* x86-64 only: GNU vectors wider than the registers there are (64 bytes without AVX-512, 128 bytes with it): their
   arithmetic is done a register at a time (parse.c vec_binop_parts) where AVX is on (-march=x86-64-v3, native), lane
   by lane otherwise; the output is the same either way. Every operator, floats, doubles and integers of each width,
   signed and unsigned, a scalar on either side, comparisons, compound assignment, and sums kept in such vectors
   round a loop. Whole numbers small enough that every result is exact. The expected output is what gcc -O1 prints
   for this file. */
#include <stdio.h>
#include <string.h>

#define VEC(name, T, bytes) typedef T name __attribute__((vector_size(bytes)));
VEC(f16, float, 64) VEC(d8, double, 64) VEC(i16, int, 64) VEC(u16, unsigned, 64) VEC(s32, short, 64)
VEC(c64, signed char, 64) VEC(b64, unsigned char, 64) VEC(q8, long long, 64) VEC(h32, unsigned short, 64)
VEC(f32x, float, 128) VEC(d16, double, 128) VEC(i32x, int, 128) VEC(q16, long long, 128)

static unsigned long long sum;
#define OUT(name, v) \
    do { \
        __typeof__(v) v_ = (v); \
        unsigned n_ = sizeof v_ / sizeof v_[0], k_; \
        printf("%s:", name); \
        for (k_ = 0; k_ < n_; k_++) { \
            long long x_ = (long long)v_[k_]; \
            sum = sum * 1000003u + (unsigned long long)x_; \
            if (k_ < 6 || k_ + 2 >= n_) printf(" %lld", x_); \
        } \
        printf("\n"); \
    } while (0)

#define FILL(v, mul, add) \
    do { \
        unsigned k_; \
        for (k_ = 0; k_ < sizeof(v) / sizeof((v)[0]); k_++) (v)[k_] = (__typeof__((v)[0]))((int)(k_ * mul + add) % 23 - 11); \
    } while (0)

#define FLOATS(V, tag) \
    __attribute__((noinline)) static void fl_##V(const V *pa, const V *pb) \
    { \
        V a = *pa, b = *pb, c; \
        OUT(tag " a+b", a + b); OUT(tag " a-b", a - b); OUT(tag " a*b", a * b); OUT(tag " -a", -a); \
        OUT(tag " a*2+b", a * 2 + b); OUT(tag " 3-a", 3 - a); OUT(tag " a/4", a / 4); \
        OUT(tag " a<b", a < b); OUT(tag " a>=b", a >= b); OUT(tag " a==b", a == b); OUT(tag " a!=1", a != 1); \
        c = a; c += b; c *= a; c -= 1; OUT(tag " c", c); \
        c = b; for (int k = 0; k < 5; k++) { c += a * (__typeof__(a[0]))k; c = c - b; } OUT(tag " loop", c); \
    }
FLOATS(f16, "f16") FLOATS(d8, "d8") FLOATS(f32x, "f32x") FLOATS(d16, "d16")

#define INTS(V, tag) \
    __attribute__((noinline)) static void in_##V(const V *pa, const V *pb, int sh) \
    { \
        V a = *pa, b = *pb, c; \
        OUT(tag " a+b", a + b); OUT(tag " a-b", a - b); OUT(tag " a*b", a * b); OUT(tag " -a", -a); OUT(tag " ~a", ~a); \
        OUT(tag " a&b", a & b); OUT(tag " a|b", a | b); OUT(tag " a^b", a ^ b); OUT(tag " a^5", a ^ 5); \
        OUT(tag " a<<sh", a << sh); OUT(tag " a>>sh", a >> sh); OUT(tag " a<<1", a << 1); OUT(tag " a>>2", a >> 2); \
        OUT(tag " a<b", a < b); OUT(tag " a>b", a > b); OUT(tag " a<=b", a <= b); OUT(tag " a==b", a == b); \
        OUT(tag " a!=b", a != b); OUT(tag " 7-a", 7 - a); \
        c = a; c += b; c ^= a; c -= 3; c &= 0x3f; c |= b; OUT(tag " c", c); \
        c = b; for (int k = 0; k < 5; k++) { c += a * (__typeof__(a[0]))k; c ^= b; } OUT(tag " loop", c); \
    }
INTS(i16, "i16") INTS(u16, "u16") INTS(s32, "s32") INTS(h32, "h32") INTS(c64, "c64") INTS(b64, "b64") INTS(q8, "q8")
INTS(i32x, "i32x") INTS(q16, "q16")

/* sums in wide vectors round a loop, read from and written to memory through pointers that are not aligned */
__attribute__((noinline)) static void kern(const float *w, const float *s, int n, float *y)
{
    f16 a0 = {0}, a1 = {0}, a2 = {0}, a3 = {0};
    for (int i = 0; i < n; i++, w += 32) {
        f16 w0, w1;
        memcpy(&w0, w, 64); memcpy(&w1, w + 16, 64);
        a0 += w0 * s[4 * i]; a1 += w1 * s[4 * i + 1]; a2 += w0 * s[4 * i + 2] - w1; a3 = a3 * 2 + w1 * s[4 * i + 3];
    }
    memcpy(y, &a0, 64); memcpy(y + 16, &a1, 64); memcpy(y + 32, &a2, 64); memcpy(y + 48, &a3, 64);
}

#define RUN2(pre, V, m1, a1, m2, a2) do { V x, y; FILL(x, m1, a1); FILL(y, m2, a2); pre##_##V(&x, &y); } while (0)
#define RUN3(pre, V, m1, a1, m2, a2, sh) do { V x, y; FILL(x, m1, a1); FILL(y, m2, a2); pre##_##V(&x, &y, sh); } while (0)
int main(void)
{
    static float w[1 + 9 * 32], s[36], y[1 + 64];
    f16 r;
    RUN2(fl, f16, 7, 3, 5, 1); RUN2(fl, d8, 3, 2, 11, 5); RUN2(fl, f32x, 9, 4, 13, 7); RUN2(fl, d16, 5, 0, 7, 9);
    RUN3(in, i16, 7, 3, 5, 1, 3); RUN3(in, u16, 3, 2, 11, 5, 2); RUN3(in, s32, 9, 4, 13, 7, 4); RUN3(in, h32, 5, 0, 7, 9, 1);
    RUN3(in, c64, 7, 1, 3, 8, 2); RUN3(in, b64, 11, 6, 5, 2, 3); RUN3(in, q8, 13, 5, 3, 3, 5); RUN3(in, i32x, 5, 7, 9, 1, 2);
    RUN3(in, q16, 7, 9, 11, 4, 7);
    for (int i = 0; i < 9 * 32; i++) w[1 + i] = (float)(i * 7 % 13 - 6);
    for (int i = 0; i < 36; i++) s[i] = (float)(i * 5 % 7 - 3);
    kern(w + 1, s, 9, y + 1);
    for (int j = 0; j < 4; j++) { memcpy(&r, y + 1 + 16 * j, 64); OUT("kern", r); }
    printf("sum %llx\n", sum);
    return 0;
}

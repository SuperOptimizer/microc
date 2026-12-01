/* x86-64 only: loops that keep more 256-bit vectors alive than there are registers for (ymm0-ymm12 without AVX-512),
   so some of the running sums live in memory. What this checks, by its output: a running sum and its value round the
   loop are one place (ra.c coalesces the copies of vectors too), a source that is in its spill slot is the
   instruction's memory operand (the left one as well where the two commute; the addend or a factor of a vfmadd with
   -ffp-contract=fast -mfma), and a scalar read from memory and put in every lane is a broadcast from memory (floats,
   doubles, 32- and 64-bit integers; 128 and 256 bits). Small whole numbers: every sum and product is exact, fused or
   not. The expected output is what gcc -O1 -mavx2 -mfma prints for this file. */
#include <stdio.h>
#include <string.h>

typedef float v8f __attribute__((vector_size(32)));
typedef double v4d __attribute__((vector_size(32)));
typedef int v8i __attribute__((vector_size(32)));
typedef long long v4q __attribute__((vector_size(32)));
typedef float v4f __attribute__((vector_size(16)));
typedef double v2d __attribute__((vector_size(16)));
typedef int v4i __attribute__((vector_size(16)));
typedef long long v2q __attribute__((vector_size(16)));

static inline v8f ld8(const float *p) { v8f v; memcpy(&v, p, 32); return v; }
static inline void st8(float *p, v8f v) { memcpy(p, &v, 32); }
static inline v4d ld4(const double *p) { v4d v; memcpy(&v, p, 32); return v; }
static inline v8i ldi(const int *p) { v8i v; memcpy(&v, p, 32); return v; }

#define AC(r) v8f c##r##0 = z, c##r##1 = z;
#define FM(r) s = a[r]; c##r##0 += s * b0; c##r##1 += s * b1;
#define ST(r) st8(t + 16 * r, c##r##0); st8(t + 16 * r + 8, c##r##1);
/* 16 sums, two rows of b and the broadcast: 19 vectors */
__attribute__((noinline)) static void tile(const float *a, const float *b, int nk, float *t)
{
    const v8f z = ld8(b) * 0.f;
    AC(0) AC(1) AC(2) AC(3) AC(4) AC(5) AC(6) AC(7)
    for (int k = 0; k < nk; k++, a += 8, b += 16) {
        const v8f b0 = ld8(b), b1 = ld8(b + 8); float s;
        FM(0) FM(1) FM(2) FM(3) FM(4) FM(5) FM(6) FM(7)
    }
    ST(0) ST(1) ST(2) ST(3) ST(4) ST(5) ST(6) ST(7)
}

/* the sum on either side of the operation, differences and products as well, doubles */
__attribute__((noinline)) static void mixd(const double *a, int n, double *out)
{
    v4d s[18];
    for (int j = 0; j < 18; j++) s[j] = ld4(a) * 0.0 + (double)j;
    v4d s0 = s[0], s1 = s[1], s2 = s[2], s3 = s[3], s4 = s[4], s5 = s[5], s6 = s[6], s7 = s[7], s8 = s[8], s9 = s[9],
        s10 = s[10], s11 = s[11], s12 = s[12], s13 = s[13], s14 = s[14], s15 = s[15], s16 = s[16], s17 = s[17];
    for (int k = 0; k < n; k++, a += 4) {
        const v4d x = ld4(a), y = x * x;
        s0 = x + s0; s1 = s1 + y; s2 = x * 0.5 + s2; s3 = s3 - x; s4 = y - s4; s5 = x + s5 + y; s6 = s6 + x * y;
        s7 = x * y + s7; s8 = s8 - x * y; s9 = y + s9; s10 = s10 + x; s11 = x - s11; s12 = s12 + y * 2.0;
        s13 = x + s13; s14 = s14 + y; s15 = y * x - s15; s16 = x + s16; s17 = s17 + s0 * 0.0 + x;
    }
    s[0] = s0; s[1] = s1; s[2] = s2; s[3] = s3; s[4] = s4; s[5] = s5; s[6] = s6; s[7] = s7; s[8] = s8; s[9] = s9;
    s[10] = s10; s[11] = s11; s[12] = s12; s[13] = s13; s[14] = s14; s[15] = s15; s[16] = s16; s[17] = s17;
    memcpy(out, s, sizeof s);
}

/* integers: sums, products and the bitwise operations with the running value on the left and on the right */
__attribute__((noinline)) static void mixi(const int *a, int n, int *out)
{
    v8i s[18];
    for (int j = 0; j < 18; j++) s[j] = ldi(a) * 0 + j;
    v8i s0 = s[0], s1 = s[1], s2 = s[2], s3 = s[3], s4 = s[4], s5 = s[5], s6 = s[6], s7 = s[7], s8 = s[8], s9 = s[9],
        s10 = s[10], s11 = s[11], s12 = s[12], s13 = s[13], s14 = s[14], s15 = s[15], s16 = s[16], s17 = s[17];
    for (int k = 0; k < n; k++, a += 8) {
        const v8i x = ldi(a), y = x * 3 + 1;
        s0 = x + s0; s1 = s1 + y; s2 = x ^ s2; s3 = s3 ^ y; s4 = (x | s4) + 1; s5 = (s5 & y) + x; s6 = x * s6 + 1;
        s7 = s7 * y + x; s8 = s8 - x; s9 = y - s9; s10 = x + s10; s11 = s11 + y; s12 = x ^ s12; s13 = s13 + x;
        s14 = y + s14; s15 = s15 * x; s16 = x + s16 + y; s17 = (s17 << 1) + x;
    }
    s[0] = s0; s[1] = s1; s[2] = s2; s[3] = s3; s[4] = s4; s[5] = s5; s[6] = s6; s[7] = s7; s[8] = s8; s[9] = s9;
    s[10] = s10; s[11] = s11; s[12] = s12; s[13] = s13; s[14] = s14; s[15] = s15; s[16] = s16; s[17] = s17;
    memcpy(out, s, sizeof s);
}

/* a scalar from memory in every lane */
__attribute__((noinline)) static void splats(const float *pf, const double *pd, const int *pi, const long long *pq, int n,
                                             double *out)
{
    v8f af = {0}; v4d ad = {0}; v8i ai = {0}; v4q aq = {0}; v4f bf = {0}; v2d bd = {0}; v4i bi = {0}; v2q bq = {0};
    for (int k = 0; k < n; k++) {
        const v8f f = {pf[k], pf[k], pf[k], pf[k], pf[k], pf[k], pf[k], pf[k]};
        const v4d d = {pd[k], pd[k], pd[k], pd[k]};
        const v8i i = {pi[k], pi[k], pi[k], pi[k], pi[k], pi[k], pi[k], pi[k]};
        const v4q q = {pq[k], pq[k], pq[k], pq[k]};
        const v4f f1 = {pf[k + 1], pf[k + 1], pf[k + 1], pf[k + 1]};
        const v2d d1 = {pd[k + 1], pd[k + 1]};
        const v4i i1 = {pi[k + 1], pi[k + 1], pi[k + 1], pi[k + 1]};
        const v2q q1 = {pq[k + 1], pq[k + 1]};
        af += f * (v8f){1, 2, 3, 4, 5, 6, 7, 8}; ad += d * (v4d){1, 2, 3, 4}; ai += i * (v8i){1, 2, 3, 4, 5, 6, 7, 8};
        aq += q + (v4q){1, 2, 3, 4}; bf += f1 * (v4f){1, 2, 3, 4}; bd += d1 * (v2d){1, 2}; bi += i1 * (v4i){1, 2, 3, 4};
        bq += q1 + (v2q){1, 2};
    }
    for (int j = 0; j < 8; j++) out[j] = af[j], out[12 + j] = ai[j];
    for (int j = 0; j < 4; j++) out[8 + j] = ad[j], out[20 + j] = (double)aq[j], out[24 + j] = bf[j], out[30 + j] = bi[j];
    for (int j = 0; j < 2; j++) out[28 + j] = bd[j], out[34 + j] = (double)bq[j];
}

int main(void)
{
    enum { K = 37 };
    static float a[K * 8], b[K * 16], t[128];
    static double da[K * 4], dout[72], sout[36], pd[K + 1];
    static int ia[K * 8], iout[144], pi[K + 1];
    static float pf[K + 1];
    static long long pq[K + 1];
    for (int i = 0; i < K * 8; i++) a[i] = (float)(i * 7 % 13 - 6), ia[i] = i * 11 % 17 - 8;
    for (int i = 0; i < K * 16; i++) b[i] = (float)(i * 5 % 11 - 5);
    for (int i = 0; i < K * 4; i++) da[i] = (double)(i * 3 % 7 - 3);
    for (int i = 0; i <= K; i++) pf[i] = (float)(i % 9 - 4), pd[i] = (double)(i % 5 - 2), pi[i] = i % 7 - 3, pq[i] = (long long)(i % 11 - 5) << 33;
    tile(a, b, K, t);
    for (int r = 0; r < 8; r++) {
        printf("tile %d:", r);
        for (int j = 0; j < 16; j++) printf(" %g", t[16 * r + j]);
        printf("\n");
    }
    mixd(da, K, dout);
    for (int r = 0; r < 18; r++) printf("mixd %d: %g %g %g %g\n", r, dout[4 * r], dout[4 * r + 1], dout[4 * r + 2], dout[4 * r + 3]);
    mixi(ia, K, iout);
    for (int r = 0; r < 18; r++) {
        printf("mixi %d:", r);
        for (int j = 0; j < 8; j++) printf(" %d", iout[8 * r + j]);
        printf("\n");
    }
    splats(pf, pd, pi, pq, K, sout);
    printf("splats:");
    for (int j = 0; j < 36; j++) printf(" %g", sout[j]);
    printf("\n");
    return 0;
}

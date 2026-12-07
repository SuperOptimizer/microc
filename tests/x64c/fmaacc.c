/* The FMA intrinsics (vfmadd, vfmsub, vfnmadd, vfnmsub; ps and pd; 128 and 256 bits) as a loop's
   accumulator, c = fma(a, b, c), which is one 231 instruction in c's register, and with the result in the place of
   either factor or of none: x64.c picks the encoding from the registers (XF_FMA) as for -ffp-contract. A GEMM
   microkernel (6 x 16 and 5 x 16 accumulators) and each form with every aliasing of its operands. Small integers
   throughout: every result is exact. The expected output is what clang -mavx2 -mfma prints. */
#include <immintrin.h>
#include <stdio.h>

static float A[64 * 6], B[64 * 16];
static double D[32];

static float sum8(__m256 v)
{
    float t[8], s = 0;
    _mm256_storeu_ps(t, v);
    for (int i = 0; i < 8; i++)
        s += t[i] * (float)(i + 1);
    return s;
}
static double sum4(__m256d v)
{
    double t[4], s = 0;
    _mm256_storeu_pd(t, v);
    for (int i = 0; i < 4; i++)
        s += t[i] * (i + 1);
    return s;
}
static float sum4f(__m128 v)
{
    float t[4], s = 0;
    _mm_storeu_ps(t, v);
    for (int i = 0; i < 4; i++)
        s += t[i] * (float)(i + 1);
    return s;
}

/* c[6][16] += a[k][6] b[k][16] */
__attribute__((noinline)) static void ukr6(int kc, const float *a, const float *b, float *c)
{
    __m256 c00 = _mm256_loadu_ps(c + 0), c01 = _mm256_loadu_ps(c + 8), c10 = _mm256_loadu_ps(c + 16), c11 = _mm256_loadu_ps(c + 24);
    __m256 c20 = _mm256_loadu_ps(c + 32), c21 = _mm256_loadu_ps(c + 40), c30 = _mm256_loadu_ps(c + 48), c31 = _mm256_loadu_ps(c + 56);
    __m256 c40 = _mm256_loadu_ps(c + 64), c41 = _mm256_loadu_ps(c + 72), c50 = _mm256_loadu_ps(c + 80), c51 = _mm256_loadu_ps(c + 88);
    for (int k = 0; k < kc; k++, b += 16, a += 6) {
        const __m256 b0 = _mm256_loadu_ps(b), b1 = _mm256_loadu_ps(b + 8);
        __m256 x = _mm256_broadcast_ss(a + 0); c00 = _mm256_fmadd_ps(x, b0, c00); c01 = _mm256_fmadd_ps(x, b1, c01);
        x = _mm256_broadcast_ss(a + 1); c10 = _mm256_fmadd_ps(x, b0, c10); c11 = _mm256_fmadd_ps(x, b1, c11);
        x = _mm256_broadcast_ss(a + 2); c20 = _mm256_fmadd_ps(x, b0, c20); c21 = _mm256_fmadd_ps(x, b1, c21);
        x = _mm256_broadcast_ss(a + 3); c30 = _mm256_fmadd_ps(x, b0, c30); c31 = _mm256_fmadd_ps(x, b1, c31);
        x = _mm256_broadcast_ss(a + 4); c40 = _mm256_fmadd_ps(x, b0, c40); c41 = _mm256_fmadd_ps(x, b1, c41);
        x = _mm256_broadcast_ss(a + 5); c50 = _mm256_fmadd_ps(b0, x, c50); c51 = _mm256_fmadd_ps(x, b1, c51);
    }
    _mm256_storeu_ps(c + 0, c00), _mm256_storeu_ps(c + 8, c01), _mm256_storeu_ps(c + 16, c10), _mm256_storeu_ps(c + 24, c11);
    _mm256_storeu_ps(c + 32, c20), _mm256_storeu_ps(c + 40, c21), _mm256_storeu_ps(c + 48, c30), _mm256_storeu_ps(c + 56, c31);
    _mm256_storeu_ps(c + 64, c40), _mm256_storeu_ps(c + 72, c41), _mm256_storeu_ps(c + 80, c50), _mm256_storeu_ps(c + 88, c51);
}
/* c[5][16] accumulated by vfnmadd, vfmsub and vfnmsub (rows 0-3) and vfmadd / vfmsub (row 4, into e) */
__attribute__((noinline)) static void ukr5(int kc, const float *a, const float *b, float *c, float *e)
{
    __m256 c00 = _mm256_setzero_ps(), c01 = c00, c10 = c00, c11 = c00, c20 = c00, c21 = c00, c30 = c00, c31 = c00, c40 = c00, c41 = c00;
    for (int k = 0; k < kc; k++, b += 16, a += 6) {
        const __m256 b0 = _mm256_loadu_ps(b), b1 = _mm256_loadu_ps(b + 8);
        __m256 x = _mm256_broadcast_ss(a + 0); c00 = _mm256_fnmadd_ps(x, b0, c00); c01 = _mm256_fnmadd_ps(b1, x, c01);
        x = _mm256_broadcast_ss(a + 1); c10 = _mm256_fnmadd_ps(x, b0, c10); c11 = _mm256_fnmadd_ps(x, b1, c11);
        x = _mm256_broadcast_ss(a + 2); c20 = _mm256_fmsub_ps(x, b0, c20); c21 = _mm256_fmsub_ps(x, b1, c21);
        x = _mm256_broadcast_ss(a + 3); c30 = _mm256_fnmsub_ps(x, b0, c30); c31 = _mm256_fnmsub_ps(x, b1, c31);
        x = _mm256_broadcast_ss(a + 4); c40 = _mm256_fmadd_ps(b0, x, c40); c41 = _mm256_fmsub_ps(x, b1, c41);
    }
    _mm256_storeu_ps(c + 0, c00), _mm256_storeu_ps(c + 8, c01), _mm256_storeu_ps(c + 16, c10), _mm256_storeu_ps(c + 24, c11);
    _mm256_storeu_ps(c + 32, c20), _mm256_storeu_ps(c + 40, c21), _mm256_storeu_ps(c + 48, c30), _mm256_storeu_ps(c + 56, c31);
    _mm256_storeu_ps(e + 0, c40), _mm256_storeu_ps(e + 8, c41);
}

/* each form with the result in each operand's place and the operands aliased */
#define FORMS(T, S, N, P, F)                                                                                                              \
    __attribute__((noinline)) static void forms_##N(T a, T b, T c)                                                               \
    {                                                                                                                                  \
        T r[4][4];                                                                                                                     \
        r[0][0] = F##fmadd_##P(a, b, c), r[1][0] = F##fmsub_##P(a, b, c), r[2][0] = F##fnmadd_##P(a, b, c);                     \
        r[3][0] = F##fnmsub_##P(a, b, c);                                                                                          \
        T x;                                                                                                                           \
        x = a, x = F##fmadd_##P(x, b, c), r[0][1] = x; /* d = first factor */                                                     \
        x = b, x = F##fmsub_##P(a, x, c), r[1][1] = x; /* d = second factor */                                                    \
        x = c, x = F##fnmadd_##P(a, b, x), r[2][1] = x; /* d = addend */                                                          \
        r[0][2] = F##fmadd_##P(a, a, a), r[1][2] = F##fmsub_##P(b, b, b), r[2][2] = F##fnmadd_##P(c, c, c);                     \
        r[3][1] = F##fnmsub_##P(a, b, a), r[3][2] = F##fnmsub_##P(b, a, b);                                                       \
        r[2][3] = F##fmadd_##P(a, c, c), r[3][3] = F##fmsub_##P(c, c, a);                                                         \
        x = a;                                                                                                                         \
        for (int i = 0; i < 3; i++)                                                                                                   \
            x = F##fmadd_##P(x, x, c);                                                                                                \
        r[0][3] = x;                                                                                                                   \
        x = c;                                                                                                                         \
        for (int i = 0; i < 4; i++)                                                                                                   \
            x = F##fnmadd_##P(a, b, x), x = F##fmsub_##P(b, a, x);                                                                   \
        r[1][3] = x;                                                                                                                   \
        for (int i = 0; i < 4; i++)                                                                                                   \
            for (int j = 0; j < 4; j++)                                                                                               \
                printf(" %g", (double)S(r[i][j]));                                                                                     \
        printf("\n");                                                                                                                  \
    }
FORMS(__m256, sum8, ps, ps, _mm256_)
FORMS(__m256d, sum4, pd, pd, _mm256_)
FORMS(__m128, sum4f, ps128, ps, _mm_)

int main(void)
{
    for (int i = 0; i < 64 * 6; i++)
        A[i] = (float)(i % 7 - 3);
    for (int i = 0; i < 64 * 16; i++)
        B[i] = (float)(i % 5 - 2);
    for (int i = 0; i < 32; i++)
        D[i] = (double)(i % 9 - 4);
    float c[96], e[16];
    for (int i = 0; i < 96; i++)
        c[i] = (float)(i % 3);
    ukr6(64, A, B, c);
    for (int r = 0; r < 6; r++) {
        float s = 0;
        for (int j = 0; j < 16; j++)
            s += c[r * 16 + j] * (float)(j + 1);
        printf("ukr6 %d %g\n", r, (double)s);
    }
    ukr5(64, A, B, c, e);
    for (int r = 0; r < 4; r++) {
        float s = 0;
        for (int j = 0; j < 16; j++)
            s += c[r * 16 + j] * (float)(j + 1);
        printf("ukr5 %d %g\n", r, (double)s);
    }
    printf("ukr5 e %g %g\n", (double)sum8(_mm256_loadu_ps(e)), (double)sum8(_mm256_loadu_ps(e + 8)));
    forms_ps(_mm256_loadu_ps(A), _mm256_loadu_ps(B + 3), _mm256_loadu_ps(A + 11));
    forms_pd(_mm256_loadu_pd(D), _mm256_loadu_pd(D + 5), _mm256_loadu_pd(D + 13));
    forms_ps128(_mm_loadu_ps(A + 2), _mm_loadu_ps(B + 7), _mm_loadu_ps(A + 19));
    return 0;
}

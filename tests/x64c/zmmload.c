/* x86-64 only: operators on 64-byte vectors of 64-bit lanes with one operand read from memory in the
   instruction itself: "vaddpd (%rax), %zmm0, %zmm0" and vmulpd, vpaddq, vpsubq so were written without EVEX.W,
   which is no instruction (llvm-test-suite UnitTests/Vector/sumarray-dbl.c died of SIGILL with -march=native).
   A machine without AVX-512F prints that it skipped, which is not the expected output. */
#include <stdio.h>
typedef double v8sd __attribute__((vector_size(64)));
typedef long v8di __attribute__((vector_size(64)));
union arr { v8sd v[16]; double d[128]; };
union arr the;
union { v8di v[16]; long d[128]; } thel;
__attribute__((target("avx512f"), noinline)) static double sums(void)
{
    v8sd sum = {0, 0, 0, 0, 0, 0, 0, 0}, prod = {1, 1, 1, 1, 1, 1, 1, 1};
    v8di ls = {0, 0, 0, 0, 0, 0, 0, 0}, ld = {0, 0, 0, 0, 0, 0, 0, 0};
    union { v8sd v; double d[8]; } s, p;
    union { v8di v; long d[8]; } a, b;
    double r = 0;
    int i;
    for (i = 0; i < 16; i++) {
        sum += the.v[i];
        prod *= the.v[i];
        ls += thel.v[i];
        ld -= thel.v[i];
    }
    s.v = sum;
    p.v = prod;
    a.v = ls;
    b.v = ld;
    for (i = 0; i < 8; i++)
        r += s.d[i] + p.d[i] / 1e9 + (double)a.d[i] - (double)b.d[i] * 3;
    return r;
}
int main(void)
{
    int i;
    if (!__builtin_cpu_supports("avx512f")) {
        printf("skipped: no AVX-512F\n");
        return 0;
    }
    for (i = 0; i < 128; i++) {
        the.d[i] = 1 + i % 7 * 0.25;
        thel.d[i] = i * 1000003L;
    }
    printf("%.6f\n", sums());
    return 0;
}

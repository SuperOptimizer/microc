/* cuda/tests/tc5/q8.cu (cuda/tests/tc5.sh): the fp8 mma.sync (m16n8k32, f32 sums; e4m3 / e5m2 for each operand) against a C
   reference. sm_100 / sm_103 have no fp8 mma.sync of their own: ptxas and px make each fp8 pair f16 and do two
   HMMA.16816 there. Prints "ok" or what differs. */
#include <cuda_runtime.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define MMA(ta, tb)                                                                                                          \
    asm volatile("mma.sync.aligned.m16n8k32.row.col.f32." ta "." tb ".f32 {%0, %1, %2, %3}, {%4, %5, %6, %7}, {%8, %9}, " \
                 "{%10, %11, %12, %13};"                                                                                     \
                 : "=f"(d[0]), "=f"(d[1]), "=f"(d[2]), "=f"(d[3])                                                            \
                 : "r"(a[0]), "r"(a[1]), "r"(a[2]), "r"(a[3]), "r"(b[0]), "r"(b[1]), "f"(c[0]), "f"(c[1]), "f"(c[2]), "f"(c[3]))

/* A 16 x 32 (row major bytes), B 32 x 8 (column major: B[n][k]), C / D 16 x 8 f32 */
__global__ void k_q8(const unsigned char *A, const unsigned char *B, const float *C, float *D, int kind)
{
    int l = threadIdx.x, g = l >> 2, t = l & 3, i;
    unsigned a[4], b[2];
    float c[4], d[4];
    for (i = 0; i < 4; i++) {
        int r = g + (i & 1) * 8, k = t * 4 + (i >> 1) * 16;
        memcpy(&a[i], A + r * 32 + k, 4);
    }
    for (i = 0; i < 2; i++)
        memcpy(&b[i], B + g * 32 + t * 4 + i * 16, 4);
    for (i = 0; i < 4; i++)
        c[i] = C[(g + (i >> 1) * 8) * 8 + t * 2 + (i & 1)];
    if (kind == 0)
        MMA("e4m3", "e4m3");
    else if (kind == 1)
        MMA("e4m3", "e5m2");
    else if (kind == 2)
        MMA("e5m2", "e4m3");
    else
        MMA("e5m2", "e5m2");
    for (i = 0; i < 4; i++)
        D[(g + (i >> 1) * 8) * 8 + t * 2 + (i & 1)] = d[i];
}

static float fp8(unsigned char v, int e5)
{
    int s = v >> 7, e = e5 ? (v >> 2) & 31 : (v >> 3) & 15, m = e5 ? v & 3 : v & 7, mb = e5 ? 2 : 3, bias = e5 ? 15 : 7;
    float x = e ? ldexpf(1.0f + m / (float)(1 << mb), e - bias) : ldexpf(m / (float)(1 << mb), 1 - bias);
    return s ? -x : x;
}

/* a byte that is a finite value of its kind, not too large */
static unsigned char pick(unsigned *seed, int e5)
{
    unsigned char v;
    do {
        *seed = *seed * 1103515245u + 12345u;
        v = (unsigned char)(*seed >> 16);
    } while (e5 ? ((v >> 2) & 31) > 18 : ((v >> 3) & 15) > 10);
    return v;
}

int main(void)
{
    unsigned char A[16 * 32], B[8 * 32], *dA, *dB;
    float C[128], D[128], *dC, *dD;
    unsigned seed = 7;
    int kind, i, j, k, bad = 0;
    cudaMalloc((void **)&dA, sizeof A);
    cudaMalloc((void **)&dB, sizeof B);
    cudaMalloc((void **)&dC, sizeof C);
    cudaMalloc((void **)&dD, sizeof D);
    for (kind = 0; kind < 4; kind++) {
        int ea = kind >> 1, eb = kind & 1;
        for (i = 0; i < 16 * 32; i++)
            A[i] = pick(&seed, ea);
        for (i = 0; i < 8 * 32; i++)
            B[i] = pick(&seed, eb);
        for (i = 0; i < 128; i++)
            C[i] = (float)(i % 7) - 3.0f;
        cudaMemcpy(dA, A, sizeof A, cudaMemcpyHostToDevice);
        cudaMemcpy(dB, B, sizeof B, cudaMemcpyHostToDevice);
        cudaMemcpy(dC, C, sizeof C, cudaMemcpyHostToDevice);
        k_q8<<<1, 32>>>(dA, dB, dC, dD, kind);
        if (cudaDeviceSynchronize()) {
            printf("kind %d: launch: %s\n", kind, cudaGetErrorString(cudaGetLastError()));
            return 1;
        }
        cudaMemcpy(D, dD, sizeof D, cudaMemcpyDeviceToHost);
        for (i = 0; i < 16; i++)
            for (j = 0; j < 8; j++) {
                double r = C[i * 8 + j], m = fabs(r);
                for (k = 0; k < 32; k++) {
                    double p = (double)fp8(A[i * 32 + k], ea) * fp8(B[j * 32 + k], eb);
                    r += p;
                    m += fabs(p);
                }
                if (fabs(D[i * 8 + j] - r) > 1e-5 * m + 1e-30) {
                    if (bad < 5)
                        printf("kind %d: d[%d][%d] = %g, not %g\n", kind, i, j, D[i * 8 + j], r);
                    bad++;
                }
            }
    }
    printf(bad ? "FAIL: %d\n" : "ok\n", bad);
    return bad != 0;
}

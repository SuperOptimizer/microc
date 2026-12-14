/* ptx.c's narrow64: 64-bit whole numbers done in 32 bits where their ranges allow, and ir.c's 64-bit divisions by a
   constant left for it. nwc's grid-stride loops count in int64_t; every value here is worked out on the device and on
   the host from the same text and must agree: quotients and remainders of negative numbers (by positive and
   negative constants), arithmetic and logical shifts of them, sums whose 32-bit halves wrap on the way to a result that
   fits ((e * 3000000000) - e * 2999999999 is e), sums that leave 32 bits (not to be narrowed), comparisons signed
   and unsigned, a min, blockIdx.y (at most 65534) in a product, and loop counters stepped by a constant and by the
   grid. */
#include <cuda_runtime.h>
#include <stdint.h>
#include <stdio.h>

#define N 5000
#define K 24

#define VALUES(e, y, tx)                                                                                              \
    v[0] = (e) / 27;                                                                                                   \
    v[1] = (e) % 27;                                                                                                   \
    v[2] = ((e) - 2500) / 6;                                                                                           \
    v[3] = ((e) - 2500) % 6;                                                                                           \
    v[4] = ((e) - 2500) / -7;                                                                                          \
    v[5] = ((e) - 2500) % -7;                                                                                          \
    v[6] = ((e) - 3000) >> 2;                                                                                          \
    v[7] = (int64_t)((uint64_t)(e) >> 3);                                                                              \
    v[8] = (int64_t)((uint64_t)((e) - 2500) >> 40);                                                                    \
    v[9] = ((e) * 3000000000LL) - (e) * 2999999999LL;                                                                  \
    v[10] = (e) + 2147483000LL;                                                                                        \
    v[11] = (e) * 1000000LL / 3;                                                                                       \
    v[12] = ((e) - 2500) < 100;                                                                                        \
    v[13] = (uint64_t)((e) - 2500) < 100u;                                                                             \
    v[14] = (e) < 1000 ? (e) : 1000;                                                                                   \
    v[15] = (int64_t)(y) * 48 + (tx) % 48;                                                                             \
    v[16] = ((int64_t)(y) * 48 + (tx) % 48) < 100;                                                                     \
    v[17] = (((e) >> 4) / 27) * 16 + ((e) & 15);                                                                       \
    v[18] = ((e) * 7 + 3) % 1000 - 500;                                                                                \
    v[19] = (((e) - 2500) * 860000) / 1000;                                                                            \
    v[20] = (int32_t)((e) * 900000);                                                                                   \
    v[21] = ((e) ^ 0x5555) & 0x7fff;                                                                                   \
    v[22] = ((e) | 1) - ((e) & ~1LL);                                                                                  \
    v[23] = ((e) << 20) >> 18;

__global__ void grid_stride(int64_t *o)
{
    int64_t v[K];
    for (int64_t e = (int64_t)blockIdx.x * 128 + threadIdx.x; e < N; e += (int64_t)gridDim.x * 128) {
        VALUES(e, blockIdx.y, threadIdx.x)
        for (int j = 0; j < K; j++)
            o[((int64_t)blockIdx.y * N + e) * K + j] = v[j];
    }
}

/* a counter stepped by a constant, in a loop of its own in each thread */
__global__ void const_step(int64_t *o)
{
    int64_t s = 0;
    for (int64_t e = threadIdx.x; e < N; e += 128)
        s += e / 9 - e % 9 + ((e - 4000) >> 1) + (e - 4000) / 5;
    o[threadIdx.x] = s;
}

int main()
{
    static int64_t h[3 * N * K], w[K];
    int64_t *o, hs[128];
    int bad = 0;
    cudaMalloc(&o, sizeof h);
    cudaMemset(o, 0, sizeof h);
    grid_stride<<<dim3(7, 3), 128>>>(o);
    cudaMemcpy(h, o, sizeof h, cudaMemcpyDeviceToHost);
    for (int y = 0; y < 3; y++)
        for (int64_t e = 0; e < N; e++) {
            int64_t *v = w;
            int tx = (int)(e % 128);
            VALUES(e, y, tx)
            for (int j = 0; j < K; j++)
                if (h[((int64_t)y * N + e) * K + j] != w[j] && bad++ < 10)
                    printf("y %d e %lld value %d: %lld, expected %lld\n", y, (long long)e, j, (long long)h[((int64_t)y * N + e) * K + j], (long long)w[j]);
        }
    const_step<<<1, 128>>>(o);
    cudaMemcpy(hs, o, sizeof hs, cudaMemcpyDeviceToHost);
    for (int t = 0; t < 128; t++) {
        int64_t s = 0;
        for (int64_t e = t; e < N; e += 128)
            s += e / 9 - e % 9 + ((e - 4000) >> 1) + (e - 4000) / 5;
        if (hs[t] != s && bad++ < 10)
            printf("const_step thread %d: %lld, expected %lld\n", t, (long long)hs[t], (long long)s);
    }
    printf("narrow64: %s\n", bad ? "FAIL" : "ok");
    return 0;
}

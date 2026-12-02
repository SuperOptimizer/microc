/* nvcc: -arch=sm_120 */
/* #pragma unroll before a loop that starts at threadIdx: "for (e = threadIdx.x; e < 1024; e += 256)", a block's
   threads staging a tile. The counter is no constant, so the asked-for unrolling could not read the condition and
   left an ordinary loop without a word, where the same loop with no pragma was given its guarded copies; now it is
   unrolled the unasked way (and a loop the pragma cannot do in device code is said so). Here: the loop every thread
   runs four times (launch_bounds 256), one whose count differs by thread (952 / 256), one in a kernel without
   launch_bounds, one with continue and break in its body, the counter of an unsigned type, and #pragma unroll 2 on
   such a loop. Every result against the host. */
#include <cuda_runtime.h>
#include <stdio.h>

enum { N = 1024, M = 952 };

__global__ void __launch_bounds__(256) ka(const unsigned *in, unsigned *o)
{
    __shared__ unsigned s[N];
    const int t = threadIdx.x;
#pragma unroll
    for (int e = threadIdx.x; e < N; e += 256) s[e] = in[e] * 3u + (unsigned)e;
    __syncthreads();
    unsigned a = 0, b = 0, c = 0, d = 0;
#pragma unroll
    for (int e = threadIdx.x; e < M; e += 256) a += s[(e + 7) % N] ^ (unsigned)e;
#pragma unroll
    for (int e = threadIdx.x; e < N; e += 256) {
        if ((e >> 8) == 1) continue;
        if (s[e] % 11u == 0) break;
        b = b * 5u + s[e];
    }
#pragma unroll
    for (unsigned e = threadIdx.x; e < N; e += 256) c += s[N - 1 - e] * (e + 1u);
#pragma unroll 2
    for (int e = threadIdx.x; e < N; e += 256) d = d * 7u + s[e ^ 3];
    o[4 * t] = a; o[4 * t + 1] = b; o[4 * t + 2] = c; o[4 * t + 3] = d;
}

__global__ void kb(const unsigned *in, unsigned *o)   /* (no launch_bounds: a thread number up to 1023) */
{
    unsigned a = 0;
#pragma unroll
    for (int e = threadIdx.x; e < N; e += 256) a = a * 3u + in[e];
    o[threadIdx.x] = a;
}

int main()
{
    static unsigned hi[N], ho[4 * 256], hb[256], *di, *dx, *db;
    for (int i = 0; i < N; i++) hi[i] = (unsigned)i * 2654435761u + 12345u;
    cudaMalloc(&di, sizeof hi); cudaMalloc(&dx, sizeof ho); cudaMalloc(&db, sizeof hb);
    cudaMemcpy(di, hi, sizeof hi, cudaMemcpyHostToDevice);
    ka<<<1, 256>>>(di, dx);
    kb<<<1, 256>>>(di, db);
    cudaMemcpy(ho, dx, sizeof ho, cudaMemcpyDeviceToHost);
    cudaMemcpy(hb, db, sizeof hb, cudaMemcpyDeviceToHost);
    static unsigned s[N];
    int bad = 0;
    for (int e = 0; e < N; e++) s[e] = hi[e] * 3u + (unsigned)e;
    for (int t = 0; t < 256; t++) {
        unsigned a = 0, b = 0, c = 0, d = 0, f = 0;
        for (int e = t; e < M; e += 256) a += s[(e + 7) % N] ^ (unsigned)e;
        for (int e = t; e < N; e += 256) {
            if ((e >> 8) == 1) continue;
            if (s[e] % 11u == 0) break;
            b = b * 5u + s[e];
        }
        for (unsigned e = t; e < N; e += 256) c += s[N - 1 - e] * (e + 1u);
        for (int e = t; e < N; e += 256) d = d * 7u + s[e ^ 3];
        for (int e = t; e < N; e += 256) f = f * 3u + hi[e];
        if ((ho[4 * t] != a || ho[4 * t + 1] != b || ho[4 * t + 2] != c || ho[4 * t + 3] != d || hb[t] != f) && bad++ < 6)
            printf("t %d: %08x %08x %08x %08x %08x, host %08x %08x %08x %08x %08x\n", t, ho[4 * t], ho[4 * t + 1], ho[4 * t + 2], ho[4 * t + 3], hb[t], a, b, c, d, f);
    }
    printf("%08x %08x %08x %08x %08x\n", ho[4 * 200], ho[4 * 200 + 1], ho[4 * 200 + 2], ho[4 * 200 + 3], hb[200]);
    printf("tidunroll: %s\n", bad ? "FAIL" : "ok");
    return 0;
}

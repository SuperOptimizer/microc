/* nvcc: -arch=sm_120 */
/* A loop from threadIdx that the threads do not all run equally often, "for (e = threadIdx.x; e < 4096; e += 288)" under
   launch_bounds(288) (14 or 15 times: nwc's staging of a weight-gradient tile): kmin % 4 copies, a loop of 4 copies
   taken while a whole round is left ("e + 864 < 4096"), then one guarded copy (parse.c, the loop of copies from
   threadIdx). Here: such loops with < and <=, a counter that is read after the loop (it is p + step past the loop's
   last test: ptx.c's early moves on the way back changed p's register and the sum made again past the exit read the
   new one), an unsigned counter, a step of 1 under launch_bounds(32), and one whose counts differ by more than the
   copies allow (it stays a loop). Every result against the host. */
#include <cuda_runtime.h>
#include <stdio.h>

enum { N = 4096, M = 4800, P = 1000 };

__global__ void __launch_bounds__(288) ka(const unsigned *in, unsigned *o)
{
    __shared__ unsigned s[N];
    const int t = threadIdx.x;
    for (int e = threadIdx.x; e < N; e += 288) s[e] = in[e] * 3u + (unsigned)e;
    __syncthreads();
    unsigned a = 0, b = 0, c = 0;
    int e;
    for (e = threadIdx.x; e < M; e += 288) a = a * 5u + s[e % N];
    for (int f = threadIdx.x; f <= P; f += 288) b += s[(f * 7) % N] ^ (unsigned)f;
    for (unsigned u = threadIdx.x; u < 3000u; u += 288u) c = c * 3u + s[u + 17u];
    o[4 * t] = a; o[4 * t + 1] = b; o[4 * t + 2] = c; o[4 * t + 3] = (unsigned)e;
}

__global__ void __launch_bounds__(32) kb(const unsigned *in, unsigned *o)
{
    unsigned a = 0, b = 0;
    for (int e = threadIdx.x; e < 100; e++) a = a * 7u + in[e];       /* 68 to 100 times: stays a loop */
    for (int e = threadIdx.x; e < 1000; e += 32) b = b * 3u + in[e];  /* 31 or 32 times */
    o[2 * threadIdx.x] = a; o[2 * threadIdx.x + 1] = b;
}

int main()
{
    static unsigned hi[N], ho[4 * 288], hb[2 * 32], *di, *dx, *db;
    for (int i = 0; i < N; i++) hi[i] = (unsigned)i * 2654435761u + 12345u;
    cudaMalloc(&di, sizeof hi); cudaMalloc(&dx, sizeof ho); cudaMalloc(&db, sizeof hb);
    cudaMemcpy(di, hi, sizeof hi, cudaMemcpyHostToDevice);
    ka<<<1, 288>>>(di, dx);
    kb<<<1, 32>>>(di, db);
    cudaMemcpy(ho, dx, sizeof ho, cudaMemcpyDeviceToHost);
    cudaMemcpy(hb, db, sizeof hb, cudaMemcpyDeviceToHost);
    static unsigned s[N];
    int bad = 0;
    for (int e = 0; e < N; e++) s[e] = hi[e] * 3u + (unsigned)e;
    for (int t = 0; t < 288; t++) {
        unsigned a = 0, b = 0, c = 0;
        int e;
        for (e = t; e < M; e += 288) a = a * 5u + s[e % N];
        for (int f = t; f <= P; f += 288) b += s[(f * 7) % N] ^ (unsigned)f;
        for (unsigned u = t; u < 3000u; u += 288u) c = c * 3u + s[u + 17u];
        if ((ho[4 * t] != a || ho[4 * t + 1] != b || ho[4 * t + 2] != c || ho[4 * t + 3] != (unsigned)e) && bad++ < 6)
            printf("t %d: %08x %08x %08x %u, host %08x %08x %08x %d\n", t, ho[4 * t], ho[4 * t + 1], ho[4 * t + 2], ho[4 * t + 3], a, b, c, e);
    }
    for (int t = 0; t < 32; t++) {
        unsigned a = 0, b = 0;
        for (int e = t; e < 100; e++) a = a * 7u + hi[e];
        for (int e = t; e < 1000; e += 32) b = b * 3u + hi[e];
        if ((hb[2 * t] != a || hb[2 * t + 1] != b) && bad++ < 6)
            printf("kb t %d: %08x %08x, host %08x %08x\n", t, hb[2 * t], hb[2 * t + 1], a, b);
    }
    printf("%08x %08x %08x %u %08x %08x\n", ho[4 * 200], ho[4 * 200 + 1], ho[4 * 200 + 2], ho[4 * 200 + 3], hb[10], hb[11]);
    printf("tidpu: %s\n", bad ? "FAIL" : "ok");
    return 0;
}

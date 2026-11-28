/* Loops the device unroller takes since 2026-11-28 (src/parse.c), each against the host's sum:
   gload     48 rounds of "s[d] = on ? in[d] : 0": a load behind a test (a loop of 8 copies; before, a loop of one)
   tid       a loop from threadIdx under launch_bounds that every thread runs equally often: 8 copies a round
   tidrest   the same with a count that is no multiple of 8 (single copies first)
   tiduneven a bound the last threads reach a round early: not that loop (they must not run a round too many)
   tidshort  launched with fewer threads than the bound allows
   The staging loops write shared memory, which the block then sums. */
#include <stdio.h>
#include <cuda_runtime.h>

#define NB 64   /* threads a block */
#define NS 1536 /* 24 rounds of 64 */

__global__ void __launch_bounds__(NB) k_gload(const float *in, float *out, int n)
{
    __shared__ float s[NB][48 + 1];
    const int i = blockIdx.x * NB + threadIdx.x;
    const bool on = i < n;
    float a = 0.f;
    for (int d = 0; d < 48; d++) { s[threadIdx.x][d] = on ? in[(size_t)i * 48 + d] : 0.f; }
    __syncthreads();
    for (int d = 0; d < 48; d++) a += s[threadIdx.x ^ 1][d] * (float)(d + 1);
    if (on) out[i] = a;
}
template <int N, int STEP> __global__ void __launch_bounds__(NB) k_tid(const float *in, float *out, int n)
{
    __shared__ float s[NS];
    float a = 0.f;
    for (int e = threadIdx.x; e < NS; e += blockDim.x) s[e] = 0.f;
    __syncthreads();
    for (int e = threadIdx.x; e < N; e += STEP) {
        const int j = blockIdx.x * 7 + e;
        s[e] = j < n ? in[j] : -1.f;
    }
    __syncthreads();
    for (int e = threadIdx.x; e < NS; e += blockDim.x) a += s[e] * (float)(e % 5 + 1);
    out[blockIdx.x * blockDim.x + threadIdx.x] = a;
}

#define NV (NB * 48 * 6)
static float hin[NV], hout[4096], ref[4096];

static int tid_ref(int N, int step, int bd, int nblk, int n)
{
    int b, t, e, bad = 0;
    for (b = 0; b < nblk; b++) {
        static float s[NS];
        for (e = 0; e < NS; e++) s[e] = 0.f;
        for (t = 0; t < bd; t++)
            for (e = t; e < N; e += step) { int j = b * 7 + e; s[e] = j < n ? hin[j] : -1.f; }
        for (t = 0; t < bd; t++) {
            float a = 0.f;
            for (e = t; e < NS; e += bd) a += s[e] * (float)(e % 5 + 1);
            if (hout[b * bd + t] != a) bad++;
        }
    }
    return bad;
}

int main(void)
{
    float *din, *dout;
    int i, d, bad, n = NB * 5 + 17; /* (the last block has threads past the end) */
    for (i = 0; i < NV; i++) hin[i] = (float)((i * 2654435761u >> 20) % 64) - 31.f; /* whole numbers: any order of sums */
    cudaMalloc(&din, sizeof hin); cudaMalloc(&dout, sizeof hout);
    cudaMemcpy(din, hin, sizeof hin, cudaMemcpyHostToDevice);

    cudaMemset(dout, 0, sizeof hout);
    k_gload<<<6, NB>>>(din, dout, n);
    cudaMemcpy(hout, dout, sizeof hout, cudaMemcpyDeviceToHost);
    for (i = 0, bad = 0; i < 6 * NB; i++) {
        int o = i ^ 1; /* the neighbour's row */
        float a = 0.f;
        for (d = 0; d < 48; d++) a += (o < n ? hin[(size_t)o * 48 + d] : 0.f) * (float)(d + 1);
        if (hout[i] != (i < n ? a : 0.f)) bad++;
    }
    printf("gload %s\n", bad ? "WRONG" : "ok");

    k_tid<NS, NB><<<5, NB>>>(din, dout, 1400);
    cudaMemcpy(hout, dout, sizeof hout, cudaMemcpyDeviceToHost);
    printf("tid %s\n", tid_ref(NS, NB, NB, 5, 1400) ? "WRONG" : "ok");
    k_tid<NS - 4 * NB, NB><<<5, NB>>>(din, dout, 1400);
    cudaMemcpy(hout, dout, sizeof hout, cudaMemcpyDeviceToHost);
    printf("tidrest %s\n", tid_ref(NS - 4 * NB, NB, NB, 5, 1400) ? "WRONG" : "ok");
    k_tid<NS - 30, NB><<<5, NB>>>(din, dout, 1400);
    cudaMemcpy(hout, dout, sizeof hout, cudaMemcpyDeviceToHost);
    printf("tiduneven %s\n", tid_ref(NS - 30, NB, NB, 5, 1400) ? "WRONG" : "ok");
    k_tid<NS, NB><<<5, 32>>>(din, dout, 1400);
    cudaMemcpy(hout, dout, sizeof hout, cudaMemcpyDeviceToHost);
    printf("tidshort %s\n", tid_ref(NS, NB, 32, 5, 1400) ? "WRONG" : "ok");
    return 0;
}

/* Small local arrays at indices the program works out (src/opt_ssa.c index_slots, 2026-11-28): the device's
   results against the host's for every permutation and flip, ints and floats, a read after a write at another
   index, and an array that must stay in memory (its address goes to a function that is not inlined). */
#include <stdio.h>
#include <cuda_runtime.h>

#define NV 512

__host__ __device__ static unsigned mix(unsigned h, unsigned v) { return (h ^ v) * 16777619u + 0x9e3779b9u; }
__device__ __noinline__ static int far_sum(const int *p) { return p[0] + 2 * p[1] + 3 * p[2]; }

__host__ __device__ static unsigned one(int i, int pf, float x)
{
    int io[3] = {i & 7, (i >> 3) & 7, (i >> 6) & 7}, nd[3] = {8, 8, 8};
    int s[3] = {0, 0, 0}, perm[3];
    float u[3], src[3] = {x, x * 2.f + 1.f, 3.f - x}, comp[3] = {0.f, 0.25f, -0.5f};
    unsigned h = 7;
    for (int d = 0; d < 3; d++) { const int pd = (pf >> (2 * d)) & 3; perm[d] = pd; if (pd < 3) s[pd] = (pf >> (8 + d)) & 1 ? nd[d] - 1 - io[d] : io[d]; }
    for (int d = 0; d < 3; d++) u[d] = -1.f;
    for (int d = 0; d < 3; d++) if (perm[d] < 3) u[perm[d]] = (pf >> (8 + d)) & 1 ? 7.f - src[d] : src[d];
    for (int d = 0; d < 3; d++) h = mix(h, (unsigned)s[d]);
    for (int d = 0; d < 3; d++) h = mix(h, (unsigned)(int)(u[d] * 16.f));
    for (int d = 0; d < 3; d++) if (perm[d] < 3) h = mix(h, (unsigned)(int)(comp[perm[d]] * 8.f) + (unsigned)s[perm[d]]);
    /* a write, then a read at another index worked out later */
    s[io[0] % 3] += 100;
    h = mix(h, (unsigned)s[io[1] % 3]);
    return h;
}
__global__ void k_idx(const float *x, unsigned *o)
{
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    static const int pfs[6] = {0x24, 0x18, 0x21, 0x09, 0x12, 0x06}; /* the 6 orders of 3 axes, two bits each */
    int keep[3];
    unsigned h = one(i, pfs[i % 6] | (i % 8) << 8, x[i]);
    for (int d = 0; d < 3; d++) keep[d] = i + d;
    keep[i % 3] = 5;
    o[i] = mix(h, (unsigned)far_sum(keep));
}

int main(void)
{
    static const int pfs[6] = {0x24, 0x18, 0x21, 0x09, 0x12, 0x06};
    static float hx[NV];
    static unsigned ho[NV];
    float *x;
    unsigned *o;
    int i, bad = 0;
    for (i = 0; i < NV; i++) hx[i] = (float)(i % 29) * 0.125f;
    cudaMalloc(&x, sizeof hx); cudaMalloc(&o, sizeof ho);
    cudaMemcpy(x, hx, sizeof hx, cudaMemcpyHostToDevice);
    k_idx<<<NV / 64, 64>>>(x, o);
    cudaMemcpy(ho, o, sizeof ho, cudaMemcpyDeviceToHost);
    for (i = 0; i < NV; i++) {
        int keep[3] = {i, i + 1, i + 2};
        keep[i % 3] = 5;
        if (ho[i] != mix(one(i, pfs[i % 6] | (i % 8) << 8, hx[i]), (unsigned)(keep[0] + 2 * keep[1] + 3 * keep[2]))) bad++;
    }
    printf("indexed locals %s\n", bad ? "WRONG" : "ok");
    return 0;
}

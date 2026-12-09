#include <cuda_runtime.h>
#include <stdio.h>
/* 64-bit atomic add to shared memory that gives the old value (atom.shared.add.u64; own SASS: a compare-and-swap loop):
   every thread adds a value past 32 bits; the old values a block sees are all different and the total is the sum */
__global__ void k(unsigned long long *o, unsigned long long *tot) {
    __shared__ unsigned long long s;
    if (threadIdx.x == 0) s = 0x100000000ull;
    __syncthreads();
    unsigned long long v = 0x100000001ull * (threadIdx.x + 1);
    o[blockIdx.x * blockDim.x + threadIdx.x] = atomicAdd(&s, v);
    __syncthreads();
    if (threadIdx.x == 0) tot[blockIdx.x] = s;
}
int main() {
    enum { B = 4, T = 256 };
    unsigned long long *o, *tot;
    int bad = 0;
    cudaMallocManaged(&o, B * T * sizeof *o);
    cudaMallocManaged(&tot, B * sizeof *tot);
    k<<<B, T>>>(o, tot);
    cudaDeviceSynchronize();
    for (int b = 0; b < B; b++) {
        unsigned long long want = 0x100000000ull + 0x100000001ull * (T * (T + 1) / 2), mx = 0;
        bad += tot[b] != want;
        /* (the old values are 2^32 plus sums of distinct v: each below the total, the largest the total less one v) */
        for (int t = 0; t < T; t++) {
            unsigned long long x = o[b * T + t];
            bad += x < 0x100000000ull || x >= want;
            if (x > mx) mx = x;
        }
        for (int t = 0; t < T; t++)
            for (int u = t + 1; u < T; u++) bad += o[b * T + t] == o[b * T + u];
        bad += mx == 0;
    }
    printf("%d\n", bad);
    return 0;
}

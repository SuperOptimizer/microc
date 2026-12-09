/* atom.shared.add.u64 that gives the old value (atomicAdd on a shared unsigned long long): every thread's old value
   is a distinct partial sum, the last sum is the total; values above 32 bits carry. */
#include <stdio.h>
#include <cuda_runtime.h>

__global__ void k(unsigned long long *out, unsigned long long *tot)
{
    __shared__ unsigned long long s;
    if (threadIdx.x == 0) s = 0xfffffff0ull;
    __syncthreads();
    unsigned long long v = 0x100000001ull * (threadIdx.x + 1);
    out[blockIdx.x * blockDim.x + threadIdx.x] = atomicAdd(&s, v);
    __syncthreads();
    if (threadIdx.x == 0) tot[blockIdx.x] = s;
}

int main(void)
{
    enum { B = 4, T = 256 };
    unsigned long long *d, *dt, h[B * T], ht[B];
    cudaMalloc(&d, sizeof h), cudaMalloc(&dt, sizeof ht);
    k<<<B, T>>>(d, dt);
    cudaMemcpy(h, d, sizeof h, cudaMemcpyDeviceToHost), cudaMemcpy(ht, dt, sizeof ht, cudaMemcpyDeviceToHost);
    for (int b = 0; b < B; b++) {
        /* (the old values in order: each the one before plus the add of the thread that saw the one before) */
        unsigned long long cur = 0xfffffff0ull;
        int ok = 1, n = 0;
        for (n = 0; n < T && ok; n++) {
            int f = -1;
            for (int t = 0; t < T; t++)
                if (h[b * T + t] == cur) f = t;
            if (f < 0) ok = 0;
            else cur += 0x100000001ull * (f + 1);
        }
        printf("block %d: total %llx, chain %s\n", b, ht[b], ok && cur == ht[b] ? "ok" : "BAD");
    }
    return 0;
}

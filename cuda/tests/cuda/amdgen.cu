#include <stdio.h>
#include <cuda_runtime.h>
__device__ __noinline__ void put(int *p, int v) { *p = v; }
__global__ void k_gen(int *o)
{
    __shared__ int s[64];
    int t = threadIdx.x;
    int *volatile g = &s[t];
    *g = t * 3;
    __syncthreads();
    o[t] = s[63 - t];
}
int main()
{
    int *o, h[64], bad = 0, t;
    cudaMalloc(&o, sizeof h);
    k_gen<<<1, 64>>>(o);
    printf("%d\n", (int)cudaDeviceSynchronize());
    cudaMemcpy(h, o, sizeof h, cudaMemcpyDeviceToHost);
    for (t = 0; t < 64; t++)
        bad += h[t] != (63 - t) * 3;
    printf("generic shared: %s\n", bad ? "WRONG" : "ok");
    return 0;
}

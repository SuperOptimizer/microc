/* MCUDA_PROF=cta: a kernel with an early return (the threads past n) and a loop long enough for the blocks to overlap;
   the results must be those of the kernel without the timing, and the profile's achieved occupancy a number at most
   the theoretical one. */
#include <stdio.h>
#include <stdlib.h>
#include <cuda_runtime.h>

__global__ void work(float *y, const float *x, int n, int iters)
{
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    float v;
    if (i >= n)
        return;
    v = x[i];
    for (int k = 0; k < iters; k++)
        v = v * 0.999f + 0.001f;
    y[i] = v + 1.0f;
}

int main(void)
{
    int n = 300001, iters = 4000, bad = 0, i, r;
    float *x = (float *)malloc(n * sizeof(float)), *y = (float *)malloc(n * sizeof(float)), *dx, *dy;
    for (i = 0; i < n; i++)
        x[i] = (float)(i % 97);
    cudaMalloc((void **)&dx, n * sizeof(float));
    cudaMalloc((void **)&dy, n * sizeof(float));
    cudaMemcpy(dx, x, n * sizeof(float), cudaMemcpyHostToDevice);
    for (r = 0; r < 3; r++)
        work<<<(n + 255) / 256, 256>>>(dy, dx, n, iters);
    cudaMemcpy(y, dy, n * sizeof(float), cudaMemcpyDeviceToHost);
    for (i = 0; i < n; i++) {
        float v = x[i];
        for (int k = 0; k < iters; k++)
            v = v * 0.999f + 0.001f;
        if (y[i] < v + 1.0f - 1e-3f || y[i] > v + 1.0f + 1e-3f)
            bad++;
    }
    printf("bad %d\n", bad);
    return bad != 0;
}

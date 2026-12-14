/* __builtin_assume in device code (C++): accepted, its argument not evaluated ("not declared" before). */
#include <cuda_runtime.h>
#include <stdio.h>

__global__ void k(int *o, int n)
{
    int c = 0;
    __builtin_assume(n > 0 && n <= 64);
    __builtin_assume(c++ == 0);
    if ((int)threadIdx.x < n) o[threadIdx.x] = (int)threadIdx.x * 3 + c;
}

int main()
{
    int h[64], *d, bad = 0;
    cudaMalloc(&d, sizeof h);
    cudaMemset(d, 0, sizeof h);
    k<<<1, 64>>>(d, 48);
    cudaMemcpy(h, d, sizeof h, cudaMemcpyDeviceToHost);
    for (int i = 0; i < 64; i++) bad += h[i] != (i < 48 ? i * 3 : 0);
    printf("assume: %s\n", bad ? "FAIL" : "ok");
    return 0;
}

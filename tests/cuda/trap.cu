/* __builtin_trap() in device code is the PTX instruction trap (it was a call of abort, which no device code defines):
   a launch in which no thread reaches it is not disturbed; one in which a thread does fails at the synchronisation. */
#include <cuda_runtime.h>
#include <stdio.h>

__global__ void k(int *o, int bad)
{
    if ((int)threadIdx.x == bad) __builtin_trap();
    o[threadIdx.x] = (int)threadIdx.x + 1;
}

int main()
{
    int h[64], *o, wrong = 0;
    cudaMalloc(&o, sizeof h);
    cudaMemset(o, 0, sizeof h);
    k<<<1, 64>>>(o, -1);
    cudaError_t e = cudaDeviceSynchronize();
    cudaMemcpy(h, o, sizeof h, cudaMemcpyDeviceToHost);
    for (int i = 0; i < 64; i++) wrong += h[i] != i + 1;
    printf("no trap: %s\n", e == cudaSuccess && !wrong ? "ok" : "FAIL");
    k<<<1, 64>>>(o, 7);
    e = cudaDeviceSynchronize();   /* (the processor run time has the error at the launch already: either is right) */
    if (e == cudaSuccess) e = cudaGetLastError();
    printf("trap: %s\n", e != cudaSuccess ? "the launch failed" : "FAIL: no error");
    return 0;
}

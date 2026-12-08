/* Stream capture and graphs on the card (mcudahw): a chain of kernels, an async copy and a memset captured once and launched
   many times gives what running them directly gives. Prints SKIP without a GPU. */
#include <cuda_runtime.h>
#include <stdio.h>

__global__ void add_k(float *x, float v, int n)
{
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < n) x[i] += v;
}
__global__ void dbl_k(float *x, int n)
{
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < n) x[i] *= 2;
}

enum { N = 4096 };

static void chain(float *d, float *h, cudaStream_t s)
{
    cudaMemsetAsync(d, 0, N * sizeof(float), s);
    add_k<<<N / 256, 256, 0, s>>>(d, 1.0f, N);
    dbl_k<<<N / 256, 256, 0, s>>>(d, N);
    add_k<<<N / 256, 256, 0, s>>>(d, 0.5f, N);
    cudaMemcpyAsync(h, d, N * sizeof(float), cudaMemcpyDeviceToHost, s);
}

int main(void)
{
    int nd = 0;
    if (cudaGetDeviceCount(&nd) || nd < 1) {
        puts("SKIP: no GPU");
        return 0;
    }
    float *d, *h;
    cudaStream_t s;
    cudaGraph_t g;
    cudaGraphExec_t x;
    if (cudaMalloc(&d, N * sizeof(float)) || cudaMallocHost(&h, N * sizeof(float)) || cudaStreamCreate(&s)) return puts("FAIL setup"), 1;
    chain(d, h, s); /* loads the kernels */
    if (cudaStreamSynchronize(s)) return puts("FAIL direct run"), 1;
    if (h[0] != 2.5f || h[N - 1] != 2.5f) return printf("FAIL direct %g\n", h[0]), 1;
    h[0] = h[N - 1] = 0;
    if (cudaStreamBeginCapture(s, cudaStreamCaptureModeGlobal)) return puts("FAIL begin"), 1;
    chain(d, h, s);
    if (cudaStreamEndCapture(s, &g)) return puts("FAIL end"), 1;
    if (h[0] != 0) return puts("FAIL captured work ran"), 1;
    if (cudaGraphInstantiateWithFlags(&x, g, 0)) return puts("FAIL instantiate"), 1;
    for (int i = 0; i < 3; i++) {
        h[0] = h[N - 1] = 0;
        if (cudaGraphLaunch(x, s) || cudaStreamSynchronize(s)) return puts("FAIL launch"), 1;
        if (h[0] != 2.5f || h[N - 1] != 2.5f) return printf("FAIL graph %g\n", h[0]), 1;
    }
    cudaGraphExecDestroy(x), cudaGraphDestroy(g), cudaStreamDestroy(s);
    puts("ok");
    return 0;
}

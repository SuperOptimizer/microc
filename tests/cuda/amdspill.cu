/* More values live at once than a thread has registers (on an AMD GPU, 256): some wait in memory. 320 sums,
   each of its own, over a loop; then all of them together. */
#include <stdio.h>
#include <cuda_runtime.h>

#define R8(X, b) X(b##0) X(b##1) X(b##2) X(b##3) X(b##4) X(b##5) X(b##6) X(b##7)
#define R64(X, b) R8(X, b##0) R8(X, b##1) R8(X, b##2) R8(X, b##3) R8(X, b##4) R8(X, b##5) R8(X, b##6) R8(X, b##7)
#define R320(X) R64(X, 1) R64(X, 2) R64(X, 3) R64(X, 4) R64(X, 5)

__global__ void k(const unsigned *in, unsigned *out, int n)
{
    int t = blockIdx.x * blockDim.x + threadIdx.x;
#define DECL(i) unsigned s##i = in[(t + i##u) % 64u];
    R320(DECL)
    for (int j = 0; j < n; j++) {
        unsigned x = in[j % 64] ^ (unsigned)j;
#define STEP(i) s##i = s##i * 2654435761u + (x ^ i##u);
        R320(STEP)
    }
    unsigned h = 0;
#define SUM(i) h = h * 31u + s##i;
    R320(SUM)
    out[t] = h;
}

int main(void)
{
    unsigned hin[64], *in, *out, ho[64], h = 0;
    for (int i = 0; i < 64; i++)
        hin[i] = (unsigned)i * 0x9e3779b9u;
    cudaMalloc(&in, sizeof hin);
    cudaMalloc(&out, sizeof ho);
    cudaMemcpy(in, hin, sizeof hin, cudaMemcpyHostToDevice);
    k<<<2, 32>>>(in, out, 5);
    cudaMemcpy(ho, out, sizeof ho, cudaMemcpyDeviceToHost);
    for (int i = 0; i < 64; i++)
        h = h * 7u + ho[i];
    printf("%s %08x\n", cudaGetLastError() == cudaSuccess ? "ok" : "error", h);
    return 0;
}

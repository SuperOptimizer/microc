/* __restrict__ on device code: what is written through one such parameter is not reached through another pointer
   (a[0] is not read again after b[0] = 2: the PTX of k_noalias has no load), and pointers without it may be the
   same memory (k_alias launched with a == b must read b's store back). Shared memory and atomics in between. */
#include <cuda_runtime.h>
#include <stdio.h>

__global__ void k_noalias(float *__restrict__ a, float *__restrict__ b)
{
    a[0] = 1; b[0] = 2; a[1] = a[0] + 1;
}

__global__ void k_alias(float *a, float *b)
{
    a[0] = 1; b[0] = 2; a[1] = a[0] + 1;
}

__device__ __noinline__ float two(float *__restrict__ p, float *q)
{
    p[0] = 5; q[0] = 7;
    return p[0] + q[0];
}

__global__ void k_mix(float *__restrict__ o, int *__restrict__ cnt, const float *__restrict__ in)
{
    __shared__ float s[64];
    s[threadIdx.x] = in[threadIdx.x];
    o[threadIdx.x] = 0;
    atomicAdd(cnt, 1);
    __syncthreads();
    float v = s[63 - threadIdx.x] + in[0];
    o[threadIdx.x] += v;
    atomicAdd(cnt, (int)o[threadIdx.x] == (int)v);
    if (threadIdx.x == 0) { float t[2]; o[64] = two(t, t + 1); o[65] = two(o + 66, o + 66); }
}

int main()
{
    float h[4], *a, *b, in[64], out[67], *din, *dout;
    int *cnt, hc = 0, bad = 0;
    cudaMalloc(&a, 16); cudaMalloc(&b, 16); cudaMalloc(&din, sizeof in); cudaMalloc(&dout, sizeof out); cudaMalloc(&cnt, 4);
    cudaMemset(a, 0, 16); cudaMemset(b, 0, 16); cudaMemset(cnt, 0, 4); cudaMemset(dout, 0, sizeof out);
    k_noalias<<<1, 1>>>(a, b);
    cudaMemcpy(h, a, 8, cudaMemcpyDeviceToHost); cudaMemcpy(h + 2, b, 4, cudaMemcpyDeviceToHost);
    if (h[0] != 1 || h[1] != 2 || h[2] != 2) { printf("noalias: %g %g %g\n", h[0], h[1], h[2]); bad = 1; }
    k_alias<<<1, 1>>>(a, a);
    cudaMemcpy(h, a, 8, cudaMemcpyDeviceToHost);
    if (h[0] != 2 || h[1] != 3) { printf("alias: %g %g (2 3)\n", h[0], h[1]); bad = 1; }
    for (int i = 0; i < 64; i++) in[i] = (float)(i + 1);
    cudaMemcpy(din, in, sizeof in, cudaMemcpyHostToDevice);
    k_mix<<<1, 64>>>(dout, cnt, din);
    cudaMemcpy(out, dout, sizeof out, cudaMemcpyDeviceToHost); cudaMemcpy(&hc, cnt, 4, cudaMemcpyDeviceToHost);
    for (int i = 0; i < 64; i++) if (out[i] != in[63 - i] + in[0]) { printf("mix %d: %g\n", i, out[i]); bad = 1; }
    if (hc != 128 || out[64] != 12 || out[66] != 7) { printf("mix: count %d, two %g, same %g\n", hc, out[64], out[66]); bad = 1; }
    printf("restrict: %s\n", bad ? "FAIL" : "ok");
    return 0;
}

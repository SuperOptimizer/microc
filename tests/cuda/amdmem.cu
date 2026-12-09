/* Memory of every kind on a GPU of our own back end: shorts and bytes in shared memory, a local array indexed by a
   value, a record copied by value, against the host. */
#include <stdio.h>
#include <cuda_runtime.h>

typedef struct { int a; float b; short c; } rec3;

__global__ void k_sh16(int *o)
{
    __shared__ short s[64];
    __shared__ unsigned char b[64];
    int t = threadIdx.x;
    s[t] = (short)(t * 300 - 5000);
    b[t] = (unsigned char)(t * 7);
    __syncthreads();
    o[t] = s[63 - t] + b[(t * 5) & 63];
}

__global__ void k_local(int *o, int n)
{
    int a[12] = {0};
    int t = threadIdx.x;
    for (int k = 0; k < 12; k++)
        a[k] = k * t + n;
    o[t] = a[t % 12] + a[(t + n) % 12];
}

__global__ void k_rec(float *o, const rec3 *r)
{
    __shared__ rec3 rs[8];
    int t = threadIdx.x;
    if (t < 8)
        rs[t] = r[t];
    __syncthreads();
    rec3 x = (t & 1) ? rs[t & 7] : rs[7 - (t & 7)];
    o[t] = (float)x.a + x.b + (float)x.c;
}

int main()
{
    int *o, h[64], bad = 0, t;
    float *of, hf[64];
    rec3 hr[8], *r;
    cudaMalloc(&o, sizeof h);
    cudaMalloc(&of, sizeof hf);
    cudaMalloc(&r, sizeof hr);
    for (t = 0; t < 8; t++)
        hr[t].a = t * 3, hr[t].b = 0.25f * t, hr[t].c = (short)(-t);
    cudaMemcpy(r, hr, sizeof hr, cudaMemcpyHostToDevice);
    k_sh16<<<1, 64>>>(o);
    printf("%d\n", (int)cudaDeviceSynchronize());
    cudaMemcpy(h, o, sizeof h, cudaMemcpyDeviceToHost);
    for (t = 0; t < 64; t++)
        bad += h[t] != (short)((63 - t) * 300 - 5000) + (unsigned char)(((t * 5) & 63) * 7);
    printf("shared shorts: %s\n", bad ? "WRONG" : "ok");
    bad = 0;
    k_local<<<1, 64>>>(o, 5);
    printf("%d\n", (int)cudaDeviceSynchronize());
    cudaMemcpy(h, o, sizeof h, cudaMemcpyDeviceToHost);
    for (t = 0; t < 64; t++)
        bad += h[t] != (t % 12) * t + 5 + ((t + 5) % 12) * t + 5;
    printf("local array: %s\n", bad ? "WRONG" : "ok");
    bad = 0;
    k_rec<<<1, 64>>>(of, r);
    printf("%d\n", (int)cudaDeviceSynchronize());
    cudaMemcpy(hf, of, sizeof hf, cudaMemcpyDeviceToHost);
    for (t = 0; t < 64; t++) {
        rec3 x = (t & 1) ? hr[t & 7] : hr[7 - (t & 7)];
        bad += hf[t] != (float)x.a + x.b + (float)x.c;
    }
    printf("records: %s\n", bad ? "WRONG" : "ok");
    return 0;
}

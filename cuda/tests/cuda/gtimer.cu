/* %globaltimer: nanoseconds, the same for all, and never backwards; and %clock64, which only has to go on. */
#include <cuda_runtime.h>
#include <stdio.h>
#include <time.h>
__global__ void t(unsigned long long *o)
{
    unsigned long long a, b, c, d;
    asm volatile("mov.u64 %0, %%globaltimer;" : "=l"(a));
    asm volatile("mov.u64 %0, %%clock64;" : "=l"(c));
    do asm volatile("mov.u64 %0, %%globaltimer;" : "=l"(b)); while (b - a < 2000000);
    asm volatile("mov.u64 %0, %%clock64;" : "=l"(d));
    if (!threadIdx.x) o[3 * blockIdx.x] = a, o[3 * blockIdx.x + 1] = b, o[3 * blockIdx.x + 2] = d - c;
}
int main()
{
    unsigned long long *d, h[12];
    struct timespec x, y;
    cudaMalloc((void **)&d, sizeof h);
    clock_gettime(CLOCK_MONOTONIC, &x);
    t<<<4, 1>>>(d);
    cudaMemcpy(h, d, sizeof h, cudaMemcpyDeviceToHost);
    clock_gettime(CLOCK_MONOTONIC, &y);
    double ns = (y.tv_sec - x.tv_sec) * 1e9 + (y.tv_nsec - x.tv_nsec);
    int bad = 0;
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) bad += h[3 * i + 1] <= h[3 * i] || !h[3 * i + 2] || (double)(long long)(h[3 * i + 1] - h[3 * j]) > ns;
    printf("%d wrong\n", bad);
    return 0;
}

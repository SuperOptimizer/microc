/* Loops and divergence on a GPU whose lanes go by masks (cuda/amd/pg.h): a loop whose count differs per lane, one with
   a break, nested ones, and a loop around a branch; each against the host. */
#include <stdio.h>
#include <cuda_runtime.h>

__host__ __device__ static int f(int t, int n)
{
    int s = 0;
    for (int k = 0; k < (t & 7) + n; k++) /* a count of each lane's own */
        s += k * t;
    for (int k = 0; k < 40; k++) { /* a break at another place in each lane */
        if (k * k > t * 3)
            break;
        s ^= k;
    }
    for (int a = 0; a < t % 5; a++)
        for (int b = 0; b <= a; b++)
            s += a * b + (t & 1 ? b : -b);
    return s;
}

__global__ void k(int *o, int n)
{
    int t = blockIdx.x * blockDim.x + threadIdx.x;
    if (t >= 100)
        return;
    o[t] = f(t, n);
}

int main()
{
    int *o, h[128], bad = 0;
    cudaMalloc(&o, sizeof h);
    cudaMemset(o, 0, sizeof h);
    k<<<2, 64>>>(o, 3);
    printf("%d\n", (int)cudaDeviceSynchronize());
    cudaMemcpy(h, o, sizeof h, cudaMemcpyDeviceToHost);
    for (int t = 0; t < 100; t++)
        if (h[t] != f(t, 3)) {
            if (bad < 4)
                printf("t %d: %d, not %d\n", t, h[t], f(t, 3));
            bad++;
        }
    printf("loops: %s\n", bad ? "WRONG" : "ok");
    return 0;
}

/* blockIdx is 0 in the first block: the device ranges had it from 1 (and blockDim from 0), so that with it at 0
   (blockIdx.x - 1) / 4 was -1, (blockIdx.x - 1) % 8 was 7 and (blockIdx.y - 1) >> 31 was 0. */
#include <cuda_runtime.h>
#include <stdio.h>

__global__ void k(int *o, int d)
{
    int b = blockIdx.x, *p = o + 8 * (blockIdx.x + 2 * blockIdx.y);
    p[0] = (b - 1) / 4;
    p[1] = (b - 1) % 8;
    p[2] = (b - 1) / d;
    p[3] = ((int)blockIdx.y - 1) >> 31;
    p[4] = ((int)blockDim.x - 2) / 2;
    p[5] = ((int)gridDim.y - 3) % 4;
    p[6] = ((int)threadIdx.x - 1) / 2;
    p[7] = ((int)blockIdx.z - 1) / 16;
}

int main()
{
    int h[32], *o, bad = 0;
    cudaMalloc(&o, sizeof h);
    cudaMemset(o, 0, sizeof h);
    k<<<dim3(2, 2), 1>>>(o, 3);
    cudaMemcpy(h, o, sizeof h, cudaMemcpyDeviceToHost);
    for (int y = 0; y < 2; y++)
        for (int x = 0; x < 2; x++) {
            const int *p = h + 8 * (x + 2 * y), w[8] = {(x - 1) / 4, (x - 1) % 8, (x - 1) / 3, (y - 1) >> 31, (1 - 2) / 2, (2 - 3) % 4, (0 - 1) / 2, (0 - 1) / 16};
            for (int i = 0; i < 8; i++)
                if (p[i] != w[i]) { printf("block (%d,%d) value %d: %d, expected %d\n", x, y, i, p[i], w[i]); bad = 1; }
        }
    printf("bidx0: %s\n", bad ? "FAIL" : "ok");
    return 0;
}

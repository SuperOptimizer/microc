/* What every launch of a [[mcc::static]] kernel's instance has in common (block size, grid rows, written with the
   row at the launch) is a number in its code: blockDim.x and gridDim.y are not read (no %ntid / %nctaid in the PTX
   of k), threadIdx.x / blockDim.x is a shift, and the results are those of the launch. gridDim.x is the run's. */
#include <cuda_runtime.h>
#include <stdio.h>

typedef struct { short b, gy; int mul; } row;
constexpr row TAB[3] = {{64, 2, 3}, {128, 3, 5}, {64, 2, 3}};

__global__ void k(const row s [[mcc::static]], int *out)
{
    int t = threadIdx.x, bl = blockIdx.x + gridDim.x * blockIdx.y;
    int *o = out + 8 * bl;
    if (t == (int)blockDim.x - 1) {
        o[0] = blockDim.x; o[1] = gridDim.y; o[2] = gridDim.x; o[3] = t / (int)blockDim.x;
        o[4] = blockDim.y + blockDim.z + gridDim.z; o[5] = s.mul * (t % (int)blockDim.x); o[6] = blockIdx.y; o[7] = 1;
    }
}

int main()
{
    static int h[8 * 5 * 3], *d; int bad = 0;
    cudaMalloc(&d, sizeof h);
    for (int j = 0; j < 3; j++) {
        volatile int jj = j, nx = 2 + j;
        cudaMemset(d, 0, sizeof h);
        k<<<dim3(nx, TAB[jj].gy), TAB[jj].b>>>(TAB[jj], d);
        cudaMemcpy(h, d, sizeof h, cudaMemcpyDeviceToHost);
        for (int y = 0; y < TAB[j].gy; y++)
            for (int x = 0; x < nx; x++) {
                const int *o = h + 8 * (x + nx * y), w[8] = {TAB[j].b, TAB[j].gy, nx, 0, 3, TAB[j].mul * (TAB[j].b - 1), y, 1};
                for (int i = 0; i < 8; i++)
                    if (o[i] != w[i]) { printf("row %d block (%d,%d) value %d: %d, expected %d\n", j, x, y, i, o[i], w[i]); bad = 1; }
            }
    }
    printf("lfacts: %s\n", bad ? "FAIL" : "ok");
    return 0;
}

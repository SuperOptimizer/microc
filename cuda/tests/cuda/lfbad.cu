/* A launch that is not what a [[mcc::static]] kernel's instance was compiled for stops the program: the row is
   read twice at the launch (for the block size and for the argument), and here the row variable is changed in
   between, by the shared-bytes parameter (the front end refuses a call or a change in the row's own tokens, not
   this): the instance of row 1 would run with row 0's block of 64 threads, its code having 128. */
#include <cuda_runtime.h>
#include <stdio.h>
#include <signal.h>
#include <unistd.h>

typedef struct { short b; int mul; } row;
constexpr row TAB[2] = {{64, 3}, {128, 5}};

__global__ void k(const row s [[mcc::static]], int *out)
{
    if (threadIdx.x == blockDim.x - 1) out[blockIdx.x] = s.mul * (int)blockDim.x;
}

static void stopped(int) { static const char m[] = "the launch that differs: stopped\n"; (void)!write(1, m, sizeof m - 1); _exit(0); }
static int set(int *p, int v) { *p = v; return 0; }

int main()
{
    int h[2] = {0, 0}, *d;
    cudaMalloc(&d, sizeof h);
    cudaMemset(d, 0, sizeof h);
    volatile int j = 1;
    k<<<2, TAB[j].b>>>(TAB[j], d);
    cudaMemcpy(h, d, sizeof h, cudaMemcpyDeviceToHost);
    printf("as compiled: %d %d\n", h[0], h[1]);
    fflush(stdout);
    signal(SIGABRT, stopped);
    int r = 0;
    k<<<2, TAB[r].b, set(&r, 1)>>>(TAB[r], d);
    cudaDeviceSynchronize();
    printf("FAIL: the launch that differs was let through\n");
    return 0;
}

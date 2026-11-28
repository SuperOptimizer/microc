/* MCUDA_SPEC (the GPU's run time, cuda/hw/mod.c): a kernel launched again and again with the same integer
   arguments gets a copy with them written in as constants. Here every kind of argument the copy may or may not
   fix: an int, the fields of a record passed by value (int, short, bytes, 64 bits), a size_t, one above 32 bits
   (which, like an address, stays a parameter), a float, a counter that changes every launch, the block's and the
   grid's sizes; then other values, more of them than a kernel gets copies for. Every launch is held against the
   host's sum. On the CPU's run time the variable does nothing and the sums are the same. */
#include <stdio.h>
#include <stdlib.h>
#include <cuda_runtime.h>

struct rec { int n; short s; unsigned char b; signed char c; long long big; float f; unsigned u; };

__device__ __host__ static unsigned one(unsigned v, int n, struct rec r, size_t m, int step, float g, unsigned bx, unsigned gx)
{
    unsigned k, h = v;
    for (k = 0; k < (unsigned)n; k++) /* (a loop count the copy knows) */
        h = h * 31u + k;
    h += (unsigned)(v / (unsigned)r.n) + (unsigned)(v % (unsigned)(r.s + 3));
    h ^= (unsigned)r.b << 8 | (unsigned char)r.c;
    h += (unsigned)(r.big >> 7) + (unsigned)(m >> 3) + (unsigned)(m >> 33);
    h += (unsigned)step * 2654435761u + (unsigned)(int)(g * 4.0f) + r.u;
    if (r.c < 0)
        h = ~h;
    return h + bx * 7u + gx * 13u + (unsigned)(int)r.f;
}

__global__ void k_spec(const unsigned *in, unsigned *out, int n, struct rec r, size_t m, int step, float g)
{
    unsigned i = blockIdx.x * blockDim.x + threadIdx.x;
    out[i] = one(in[i], n, r, m, step, g, blockDim.x, gridDim.x);
}

#define N 4096
static unsigned hin[N], hout[N];
static unsigned *din, *dout;
static int step, bad;

static void run(int n, struct rec r, size_t m, float g, unsigned bx)
{
    unsigned i, gx = N / bx, sum = 0;
    k_spec<<<gx, bx>>>(din, dout, n, r, m, step, g);
    cudaMemcpy(hout, dout, sizeof hout, cudaMemcpyDeviceToHost);
    for (i = 0; i < N; i++) {
        if (hout[i] != one(hin[i], n, r, m, step, g, bx, gx))
            bad++;
        sum = sum * 16777619u ^ hout[i];
    }
    printf("%2d n %d r %d %d %d %d %lld %g %u m %lu g %g block %u: %08x\n", step, n, r.n, r.s, r.b, r.c, r.big, r.f, r.u, (unsigned long)m, g, bx, sum);
    step++;
}

int main(void)
{
    struct rec a = {7, 5, 200, 3, 0x123456789abcLL, 2.5f, 99u}, b;
    unsigned i;
    setenv("MCUDA_SPEC", "2", 0);
    setenv("MCUDA_SPEC_SYNC", "1", 0); /* (the copies made in the launch that asks, not behind the program: every later launch runs one) */
    for (i = 0; i < N; i++)
        hin[i] = i * 2246822519u + 12345u;
    cudaMalloc(&din, sizeof hin);
    cudaMalloc(&dout, sizeof hout);
    cudaMemcpy(din, hin, sizeof hin, cudaMemcpyHostToDevice);
    for (i = 0; i < 6; i++) /* the same: a copy after the second */
        run(12, a, 1000, 0.75f, 64);
    for (i = 0; i < 4; i++) /* another count: a second copy */
        run(5, a, 1000, 0.75f, 64);
    run(12, a, 1000, 0.75f, 64); /* the first again */
    b = a;
    b.c = -3; b.s = -1; b.b = 7;
    for (i = 0; i < 4; i++) /* other fields */
        run(12, b, 1000, 0.75f, 64);
    for (i = 0; i < 4; i++) /* another block, another float */
        run(12, b, 1000, 1.25f, 128);
    for (i = 0; i < 3; i++) /* a size above 32 bits */
        run(12, a, ((size_t)5 << 33) + 8 * i, 0.75f, 64);
    for (i = 0; i < 12; i++) /* the count changing all the time: a parameter again */
        run(3 + (int)i, a, 1000, 0.75f, 64);
    for (i = 0; i < 3; i++)
        run(12, a, 1000, 0.75f, 64);
    printf(bad ? "WRONG %d\n" : "all as the host has them\n", bad);
    return 0;
}

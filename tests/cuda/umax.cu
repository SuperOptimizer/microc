/* Folds by what a value can be at most, and what a kernel no longer holds in registers (2026-11-28; src/ir.c fold
   MCC_NOUMAX and MCC_NONSWD, src/ptx.c MCC_NOPARMW and MCC_NOSPREM): a shift, a mask and a division by 2^k of a
   masked value, the distance of two places in one array, the 64-bit widening of an int sum with a constant,
   the 32-bit halves of a record parameter's words, and threadIdx / blockIdx read in several blocks. The device's
   results against the host's, with values at the edges (a mask that is the whole value, negative ints, sums
   that stay inside an int). */
#include <stdio.h>
#include <stdint.h>
#include <cuda_runtime.h>

#define NV 1024

typedef struct { int a; unsigned sr; short lo, hi; int n; long long w; float f; int g; } rec_t;
typedef struct { int tid, bx, by, bd; } idx_t;

__host__ __device__ static unsigned long long mix(unsigned long long h, unsigned long long v)
{
    return (h ^ v) * 0x9e3779b97f4a7c15ull + 0x7f4a7c15ull;
}

__host__ __device__ static unsigned long long one(idx_t t, rec_t r, int W, int ox0, unsigned long long id0, const int *tab, const int *tabN)
{
    const int lane = t.tid & 31, part = lane / 32, i0 = part * 32, ks = t.tid >> 5;
    const int half = lane / 16, q = lane % 8, hi3 = (lane & 31) >> 3;
    unsigned long long h = 1;
    /* (lane & 31) >> 5 is 0, so every key below is one base and a constant */
    for (int i = 0; i < 6; i++) {
        const int ii = i0 + i * 5, row = 2 * ks + (ii >> 4);
        h = mix(h, (id0 + (unsigned long long)(r.a + (row & 7))) * (unsigned long long)W + (unsigned long long)(ox0 + (ii & 15)));
    }
    h = mix(h, (unsigned long long)half * 3 + (unsigned long long)q * 5 + (unsigned long long)hi3 * 7);
    h = mix(h, (unsigned long long)(t.tid & 255 & 1023));          /* a mask over a value that has no other bits */
    h = mix(h, (unsigned long long)((t.tid & 7) >> 3));             /* 0 */
    h = mix(h, (unsigned long long)((unsigned)(t.tid | 0x80000000u) >> 31)); /* not 0: the bound is the whole word */
    /* int sums made wider: negative, and with a subtracted constant */
    h = mix(h, (unsigned long long)(long long)(ox0 - 37) + (unsigned long long)(long long)(r.a + 11));
    h = mix(h, (unsigned long long)(long long)(r.n - t.tid) + (unsigned long long)(long long)(t.tid + 2147480000 - 2147480000));
    /* the distance of two places in one array (the round trip ufsm rounds an offset with) */
    h = mix(h, (unsigned long long)(((const char *)tabN - (const char *)tab + 31) & ~31));
    /* halves and smaller parts of the record's words */
    h = mix(h, r.sr);
    h = mix(h, (unsigned long long)(long long)r.lo * 3 + (unsigned long long)(long long)r.hi);
    h = mix(h, (unsigned long long)r.w + (unsigned long long)(long long)r.g);
    if (t.bx & 1) h = mix(h, (unsigned long long)(t.tid * 3 + t.by));
    else h = mix(h, (unsigned long long)(t.tid + t.bd * 5));
    if (r.sr > 3u && (t.tid & 3) == 1) h = mix(h, r.sr ^ (unsigned)t.bx);
    if (r.f > 0.5f) h = mix(h, (unsigned long long)(int)(r.f * 8.f) + (unsigned)t.tid);
    return h;
}

__global__ void k_umax(rec_t r, int W, int ox0, unsigned long long id0, unsigned long long *o)
{
    static const int tab[24] = {0};
    idx_t t;
    /* (threadIdx and blockIdx read on both sides of branches and after them) */
    t.tid = threadIdx.x; t.bx = blockIdx.x; t.by = blockIdx.y; t.bd = blockDim.x;
    unsigned long long h = one(t, r, W, ox0, id0, tab, tab + 17);
    if (threadIdx.x > 5) h = mix(h, threadIdx.x + blockIdx.x);
    for (int k = 0; k < (int)(threadIdx.x & 3); k++) h = mix(h, blockIdx.x * 7 + k + threadIdx.x);
    o[(blockIdx.y * gridDim.x + blockIdx.x) * blockDim.x + threadIdx.x] = h;
}

int main(void)
{
    static const int tab[24] = {0};
    static unsigned long long ho[NV];
    unsigned long long *o;
    rec_t r;
    int bad = 0, pass;
    cudaMalloc(&o, sizeof ho);
    for (pass = 0; pass < 3; pass++) {
        const int W = pass == 0 ? 640 : pass == 1 ? 1 : 100003, ox0 = pass == 0 ? 48 : pass == 1 ? -5 : 2000000;
        const unsigned long long id0 = pass == 0 ? 123456789ull : pass == 1 ? 0 : 0xfedcba9876543210ull;
        const int nb = 4, ng = 2, bd = NV / (nb * ng);
        r.a = pass == 0 ? 3 : pass == 1 ? -9 : 70000; r.sr = pass == 0 ? 0x9e3779b9u : pass == 1 ? 0 : 5u;
        r.lo = (short)(pass == 0 ? -3 : 300); r.hi = (short)(pass == 1 ? -32768 : 17); r.n = pass == 2 ? -2000000000 : 1000;
        r.w = pass == 0 ? -1ll : 0x123456789abcdefll; r.f = pass == 1 ? 0.25f : 3.5f; r.g = pass == 0 ? -77 : 5;
        k_umax<<<dim3(nb, ng), bd>>>(r, W, ox0, id0, o);
        cudaMemcpy(ho, o, sizeof ho, cudaMemcpyDeviceToHost);
        for (int by = 0; by < ng; by++) for (int bx = 0; bx < nb; bx++) for (int tx = 0; tx < bd; tx++) {
            idx_t t;
            t.tid = tx; t.bx = bx; t.by = by; t.bd = bd;
            unsigned long long h = one(t, r, W, ox0, id0, tab, tab + 17);
            if (tx > 5) h = mix(h, (unsigned)(tx + bx));
            for (int k = 0; k < (tx & 3); k++) h = mix(h, (unsigned)(bx * 7 + k + tx));
            if (ho[(by * nb + bx) * bd + tx] != h) bad++;
        }
    }
    printf("bounds, parameter halves and special registers %s\n", bad ? "WRONG" : "ok");
    return 0;
}

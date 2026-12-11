/* lat.cu: dependent-chain latency (one thread) and issue throughput (every SM full, independent chains) of single
   instructions, by clock64. Run twice, MCUDA_SASS=own and MCUDA_SASS=driver: for a fixed-latency instruction own's chain
   time is the stall count its table gives (own slower than driver: the table waits too long), and a result that
   differs from the driver's means the table waits too little (a fixed-latency result read before it is there). */
#include <cuda_runtime.h>
#include <stdio.h>
#include <string.h>

#define CH 64     /* instructions in the unrolled chain */
#define IT 64     /* times round it */
#define IND 8     /* independent chains per thread, for throughput */

#define R8(x) x x x x x x x x
#define R64(x) R8(R8(x))

/* a 32-bit chain: v = OP(v) CH times, IT times */
#define LAT32(NAME, ASM)                                                                                               \
    extern "C" __global__ void lat_##NAME(unsigned *o, unsigned long long *t, unsigned s)                             \
    {                                                                                                                  \
        unsigned v = s + threadIdx.x, k = s | 1;                                                                       \
        unsigned long long c0, c1;                                                                                     \
        __syncthreads();                                                                                               \
        asm volatile("mov.u64 %0, %%clock64;" : "=l"(c0) :: "memory");                                               \
        for (int i = 0; i < IT; i++) { R64(asm volatile(ASM : "+r"(v) : "r"(k));) }                                    \
        asm volatile("mov.u64 %0, %%clock64;" : "=l"(c1) :: "memory");                                               \
        o[blockIdx.x * blockDim.x + threadIdx.x] = v;                                                                  \
        if (threadIdx.x == 0) t[blockIdx.x] = c1 - c0;                                                                 \
    }                                                                                                                  \
    extern "C" __global__ void thr_##NAME(unsigned *o, unsigned long long *t, unsigned s)                             \
    {                                                                                                                  \
        unsigned v0 = s + threadIdx.x, v1 = v0 + 1, v2 = v0 + 2, v3 = v0 + 3, v4 = v0 + 4, v5 = v0 + 5, v6 = v0 + 6,  \
                 v7 = v0 + 7, k = s | 1;                                                                               \
        unsigned long long c0, c1;                                                                                     \
        __syncthreads();                                                                                               \
        asm volatile("mov.u64 %0, %%clock64;" : "=l"(c0) :: "memory");                                               \
        for (int i = 0; i < IT; i++) {                                                                                 \
            R8(asm volatile(ASM : "+r"(v0) : "r"(k)); asm volatile(ASM : "+r"(v1) : "r"(k));                          \
               asm volatile(ASM : "+r"(v2) : "r"(k)); asm volatile(ASM : "+r"(v3) : "r"(k));                          \
               asm volatile(ASM : "+r"(v4) : "r"(k)); asm volatile(ASM : "+r"(v5) : "r"(k));                          \
               asm volatile(ASM : "+r"(v6) : "r"(k)); asm volatile(ASM : "+r"(v7) : "r"(k));)                         \
        }                                                                                                              \
        __syncthreads();                                                                                               \
        asm volatile("mov.u64 %0, %%clock64;" : "=l"(c1) :: "memory");                                               \
        o[blockIdx.x * blockDim.x + threadIdx.x] = v0 ^ v1 ^ v2 ^ v3 ^ v4 ^ v5 ^ v6 ^ v7;                             \
        if (threadIdx.x == 0) {                                                                                        \
            unsigned sm;                                                                                               \
            asm volatile("mov.u32 %0, %%smid;" : "=r"(sm));                                                            \
            t[3 * blockIdx.x] = c0, t[3 * blockIdx.x + 1] = c1, t[3 * blockIdx.x + 2] = sm;                            \
        }                                                                                                              \
    }

LAT32(iadd, "add.u32 %0, %0, %1;")
LAT32(imad, "mad.lo.u32 %0, %0, %1, %1;")
LAT32(lop3, "xor.b32 %0, %0, %1;")
LAT32(shf, "shf.l.wrap.b32 %0, %0, %0, %1;")
LAT32(popc, "popc.b32 %0, %0;")
LAT32(fadd, "add.rn.f32 %0, %0, %1;")
LAT32(fmul, "mul.rn.f32 %0, %0, %1;")
LAT32(ffma, "fma.rn.f32 %0, %0, %1, %1;")
LAT32(hfma2, "fma.rn.f16x2 %0, %0, %1, %1;")
LAT32(ex2, "ex2.approx.ftz.f32 %0, %0;")
LAT32(rcp, "rcp.approx.ftz.f32 %0, %0;")
LAT32(i2f, "cvt.rn.f32.u32 %0, %0;")
LAT32(f2i, "cvt.rzi.u32.f32 %0, %0;")
LAT32(f2f16, "{ .reg .b16 h; cvt.rn.f16.f32 h, %0; cvt.f32.f16 %0, h; }")
LAT32(shfl, "shfl.sync.bfly.b32 %0, %0, 1, 31, -1;")
LAT32(prmt, "prmt.b32 %0, %0, %1, 0x3210;")
LAT32(bfe, "bfe.u32 %0, %0, 3, 7;")
LAT32(setp, "{ .reg .pred p; setp.lt.u32 p, %0, %1; selp.u32 %0, %1, %0, p; }")

/* a shared-memory pointer chase: v = sh[v] */
extern "C" __global__ void lat_lds(unsigned *o, unsigned long long *t, unsigned s)
{
    __shared__ unsigned sh[1024];
    for (int i = threadIdx.x; i < 1024; i += blockDim.x) sh[i] = (unsigned)(i + 1 + (int)s) & 1023;
    __syncthreads();
    unsigned v = threadIdx.x & 1023;
    unsigned long long c0, c1;
    asm volatile("mov.u64 %0, %%clock64;" : "=l"(c0) :: "memory");
    for (int i = 0; i < IT; i++) { R64(v = sh[v];) }
    asm volatile("mov.u64 %0, %%clock64;" : "=l"(c1) :: "memory");
    o[blockIdx.x * blockDim.x + threadIdx.x] = v;
    if (threadIdx.x == 0) t[blockIdx.x] = c1 - c0;
}
/* a global pointer chase within 4 KB (L1 hits after the first round) */
extern "C" __global__ void lat_ldg(unsigned *o, unsigned long long *t, unsigned s)
{
    const unsigned *g = o + 65536;   /* (main fills it: g[i] = i + 1 mod 1024) */
    unsigned v = (threadIdx.x + s) & 1023;
    for (int i = 0; i < 1024; i++) v = g[v];   /* warm */
    unsigned long long c0, c1;
    asm volatile("mov.u64 %0, %%clock64;" : "=l"(c0) :: "memory");
    for (int i = 0; i < IT; i++) { R64(v = g[v];) }
    asm volatile("mov.u64 %0, %%clock64;" : "=l"(c1) :: "memory");
    o[blockIdx.x * blockDim.x + threadIdx.x] = v;
    if (threadIdx.x == 0) t[blockIdx.x] = c1 - c0;
}
/* a tensor-core chain: d = a * b + d, m16n8k16 bf16, f32 accumulators */
extern "C" __global__ void lat_hmma(unsigned *o, unsigned long long *t, unsigned s)
{
    unsigned a0 = 0x3f803f80u + s, a1 = a0, a2 = a0, a3 = a0, b0 = 0x3c003c00u, b1 = b0;
    float d0 = 0, d1 = 0, d2 = 0, d3 = 0;
    unsigned long long c0, c1;
    __syncthreads();
    asm volatile("mov.u64 %0, %%clock64;" : "=l"(c0) :: "memory");
    for (int i = 0; i < IT; i++) {
        R64(asm volatile("mma.sync.aligned.m16n8k16.row.col.f32.bf16.bf16.f32 {%0,%1,%2,%3}, {%4,%5,%6,%7}, {%8,%9}, {%0,%1,%2,%3};"
                         : "+f"(d0), "+f"(d1), "+f"(d2), "+f"(d3) : "r"(a0), "r"(a1), "r"(a2), "r"(a3), "r"(b0), "r"(b1));)
    }
    asm volatile("mov.u64 %0, %%clock64;" : "=l"(c1) :: "memory");
    o[blockIdx.x * blockDim.x + threadIdx.x] = __float_as_uint(d0 + d1 + d2 + d3);
    if (threadIdx.x == 0) t[blockIdx.x] = c1 - c0;
}

#define OPS(X) X(iadd) X(imad) X(lop3) X(shf) X(popc) X(fadd) X(fmul) X(ffma) X(hfma2) X(ex2) X(rcp) X(i2f) X(f2i) \
    X(f2f16) X(shfl) X(prmt) X(bfe) X(setp)
#define NAME(n) #n,
static const char *names[] = {OPS(NAME) "lds", "ldg", "hmma"};
enum { NOPS = sizeof names / sizeof *names, NTHR = NOPS - 3 };
/* launch op q's latency (thr 0) or throughput (thr 1) kernel */
static void launch(int q, int thr, unsigned grid, unsigned block, unsigned *o, unsigned long long *t)
{
    int k = 0;
#define L(n) if (q == k++) { if (thr) thr_##n<<<grid, block>>>(o, t, 7); else lat_##n<<<grid, block>>>(o, t, 7); return; }
    OPS(L)
    if (q == k++) { lat_lds<<<grid, block>>>(o, t, 7); return; }
    if (q == k++) { lat_ldg<<<grid, block>>>(o, t, 7); return; }
    if (q == k++) { lat_hmma<<<grid, block>>>(o, t, 7); return; }
}

int main(int argc, char **argv)
{
    int sms = 0;
    cudaDeviceGetAttribute(&sms, (enum cudaDeviceAttr)16, 0);
    unsigned *o, *h = (unsigned *)malloc(65536 * 4 + 1024 * 4);
    unsigned long long *t, ht[4096];
    cudaMalloc((void **)&o, 65536 * 4 + 1024 * 4);
    cudaMalloc((void **)&t, 4096 * 8);
    for (int i = 0; i < 1024; i++) h[65536 + i] = (unsigned)(i + 1) & 1023;
    cudaMemcpy(o, h, 65536 * 4 + 1024 * 4, cudaMemcpyHostToDevice);
    printf("%-6s %9s %9s %10s (SMs %d)\n", "op", "lat clk", "thr/clk/SM", "check", sms);
    for (int q = 0; q < NOPS; q++) {
        if (argc > 1 && !strstr(argv[1], names[q])) continue;
        double lat = 0, thr = 0;
        unsigned chk = 0;
        for (int rep = 0; rep < 2; rep++) {   /* the second: loaded, warm */
            launch(q, 0, 1, 32, o, t);
            if (cudaDeviceSynchronize()) { printf("%-6s error\n", names[q]); break; }
            cudaMemcpy(ht, t, 8, cudaMemcpyDeviceToHost);
            cudaMemcpy(h, o, 32 * 4, cudaMemcpyDeviceToHost);
            lat = (double)ht[0] / (CH * IT);
            chk = 0;
            for (int i = 0; i < 32; i++) chk = chk * 31 + h[i];
        }
        if (q < NTHR) {
            const int blocks = sms * 4, th = 256;
            for (int rep = 0; rep < 2; rep++) {
                launch(q, 1, (unsigned)blocks, th, o, t);
                cudaDeviceSynchronize();
            }
            cudaMemcpy(ht, t, (size_t)blocks * 3 * 8, cudaMemcpyDeviceToHost);
            /* warp-instructions per clock per SM: each thread IT x 8 rounds x 8 chains. Per SM the span from its first
               block's start to its last one's end on its own clock (a block's own c1 - c0 alone counted only the time
               it ran: where the blocks of an SM did not all run at once, that was shorter than the SM's and the rate
               above the 4 an SM can issue - ptxas's FADD at 6.0, sm_89's FFMA at 10.2); the work of the blocks it ran
               over the longest such span */
            double best = 0;
            for (int m = 0; m < 1024; m++) {
                unsigned long long lo = ~0ull, hi = 0;
                int nb = 0;
                for (int b = 0; b < blocks; b++)
                    if (ht[3 * b + 2] == (unsigned long long)m) {
                        lo = ht[3 * b] < lo ? ht[3 * b] : lo;
                        hi = ht[3 * b + 1] > hi ? ht[3 * b + 1] : hi;
                        nb++;
                    }
                if (nb && hi > lo) {
                    double r = (double)(nb * th / 32) * IT * 8 * IND / (double)(hi - lo);
                    if (best == 0 || r < best) best = r;
                }
            }
            thr = best;
        }
        printf("%-6s %9.2f %9.2f %10x\n", names[q], lat, thr, chk);
    }
    return 0;
}

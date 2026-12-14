/* cuda/tests/tc5/tc5.cu (cuda/tests/tc5.sh): tcgen05 (cta_group::1, M 128) GEMM probe for sm_100a / sm_103a.
   KIND 0 kind::f16 bf16 (K 16 an mma), 1 kind::f8f6f4 e4m3 (K 32), 2 kind::mxf8f6f4 e4m3 scale_vec::1X (K 32, ue8m0 per 32),
   3 kind::mxf4 e2m1 scale_vec::2X (K 64, ue8m0 per 32), 4 kind::mxf4nvf4 e2m1 scale_vec::4X (K 64, ue8m0 per 16).
   Every kind: 32 bytes of K a row an mma, so the shared layout is the same in bytes: a stage BKB = 128 bytes of K (4 mmas),
   K-major, no swizzle: core matrices of 8 rows x 16 bytes, (row / 8) * 1024 + (kbyte / 16) * 128 + (row % 8) * 16
   (LBO 128: K-adjacent cores, SBO 1024: 8-row groups). Scale factors: chunks of 128 rows x 4 bytes, byte (r % 32) * 16 +
   (r / 32) * 4 + j, copied to TMEM by tcgen05.cp 32x128b.warpx4 (4 columns a chunk).
   usage: tc5 KIND N M K [peak_iters] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <cuda_runtime.h>

#ifndef KIND
#define KIND 0
#endif
#ifndef PDIST
#define PDIST 2
#endif
enum { BM = 128, BKB = 128, ST = 4, NT = 128, PD = PDIST };
/* scale chunks a stage (each 4 scale bytes a row) */
#define NCH (KIND == 2 ? 1 : KIND == 3 ? 2 : KIND == 4 ? 4 : 0)
#define KPB (KIND == 0 ? 64 : KIND <= 2 ? 128 : 256) /* K elements a stage */

__device__ __forceinline__ uint32_t smaddr(const void *p) { return (uint32_t)__cvta_generic_to_shared(p); }
__device__ __forceinline__ uint64_t sdesc(uint32_t a, uint32_t lbo, uint32_t sbo)
{
    return (uint64_t)((a >> 4) & 0x3fff) | (uint64_t)((lbo >> 4) & 0x3fff) << 16 | (uint64_t)((sbo >> 4) & 0x3fff) << 32 | 1ull << 46;
}
__device__ __forceinline__ void mbar_init(uint32_t a, int n) { asm volatile("mbarrier.init.shared::cta.b64 [%0], %1;" ::"r"(a), "r"(n)); }
__device__ __forceinline__ void mbar_wait(uint32_t a, uint32_t ph)
{
    asm volatile("{\n .reg .pred p;\n W: mbarrier.try_wait.parity.shared::cta.b64 p, [%0], %1;\n @!p bra W;\n}" ::"r"(a), "r"(ph) : "memory");
}
__device__ __forceinline__ void mma(uint32_t d, uint64_t a, uint64_t b, uint32_t id, int acc, uint32_t sfa, uint32_t sfb)
{
#if KIND == 0
    asm volatile("{\n .reg .pred p;\n setp.ne.b32 p, %4, 0;\n tcgen05.mma.cta_group::1.kind::f16 [%0], %1, %2, %3, p;\n}" ::"r"(d), "l"(a), "l"(b), "r"(id), "r"(acc));
#elif KIND == 1
    asm volatile("{\n .reg .pred p;\n setp.ne.b32 p, %4, 0;\n tcgen05.mma.cta_group::1.kind::f8f6f4 [%0], %1, %2, %3, p;\n}" ::"r"(d), "l"(a), "l"(b), "r"(id), "r"(acc));
#elif KIND == 2
    asm volatile("{\n .reg .pred p;\n setp.ne.b32 p, %4, 0;\n tcgen05.mma.cta_group::1.kind::mxf8f6f4.block_scale.scale_vec::1X [%0], %1, %2, %3, [%5], [%6], p;\n}" ::"r"(d), "l"(a), "l"(b), "r"(id), "r"(acc), "r"(sfa), "r"(sfb));
#elif KIND == 3
    asm volatile("{\n .reg .pred p;\n setp.ne.b32 p, %4, 0;\n tcgen05.mma.cta_group::1.kind::mxf4.block_scale.scale_vec::2X [%0], %1, %2, %3, [%5], [%6], p;\n}" ::"r"(d), "l"(a), "l"(b), "r"(id), "r"(acc), "r"(sfa), "r"(sfb));
#else
    asm volatile("{\n .reg .pred p;\n setp.ne.b32 p, %4, 0;\n tcgen05.mma.cta_group::1.kind::mxf4nvf4.block_scale.scale_vec::4X [%0], %1, %2, %3, [%5], [%6], p;\n}" ::"r"(d), "l"(a), "l"(b), "r"(id), "r"(acc), "r"(sfa), "r"(sfb));
#endif
}
/* the instruction descriptor: f32 sums, K-major A and B, N / 8 at bit 17, M / 16 at 24; block-scaled: ue8m0, sf ids */
__host__ __device__ uint32_t idesc(int n, int asf, int bsf)
{
    uint32_t d = (uint32_t)(n >> 3) << 17 | (uint32_t)(BM >> 4) << 24;
#if KIND == 0
    d |= 1u << 4 | 1u << 7 | 1u << 10;   /* f32 D, bf16 A, B */
#elif KIND == 1
    d |= 1u << 4;                        /* f32 D, e4m3 (0) */
#elif KIND == 2
    d |= 1u << 23 | (uint32_t)bsf << 4 | (uint32_t)asf << 29;   /* e4m3 (0), ue8m0 */
#else
    d |= 1u << 7 | 1u << 10 | 1u << 23 | (uint32_t)bsf << 4 | (uint32_t)asf << 29;   /* e2m1 (1) under mxf4 / mxf4nvf4, ue8m0 */
#endif
    return d;
}

/* C [M][N] f32 = A [M][K] B [N][K]^T (bytes of K: KB), scales SA [M][KS], SB [N][KS]; peak > 0: one stage, mma'd peak times */
__global__ void __launch_bounds__(NT) k_tc5(const uint8_t *A, const uint8_t *B, const uint8_t *SA, const uint8_t *SB, float *C, int N, int KB, int KS, int peak)
{
    extern __shared__ __align__(1024) uint8_t sm[];
    __shared__ __align__(8) uint64_t bar[ST + 1];
    __shared__ uint32_t tbase;
    const int tid = threadIdx.x, w = tid >> 5, l = tid & 31;
    const int64_t m0 = (int64_t)blockIdx.y * BM, n0 = (int64_t)blockIdx.x * N;
    const int sa_b = BM * BKB, sb_b = N * BKB, sc_b = NCH * 512 * (1 + N / 128), stb = sa_b + sb_b + sc_b;
    const uint32_t s0 = smaddr(sm);
    const int ncol = N + 2 * NCH * 4 * (1 + N / 128) <= 256 ? (N + 2 * NCH * 4 * (1 + N / 128) <= 128 ? 128 : 256) : 512;
    if (w == 0) {
        asm volatile("tcgen05.alloc.cta_group::1.sync.aligned.shared::cta.b32 [%0], %1;" ::"r"(smaddr(&tbase)), "r"(ncol));
        asm volatile("tcgen05.relinquish_alloc_permit.cta_group::1.sync.aligned;");
    }
    if (tid == 0)
        for (int i = 0; i <= ST; i++) mbar_init(smaddr(&bar[i]), 1);
    asm volatile("fence.mbarrier_init.release.cluster;");
    asm volatile("tcgen05.fence::before_thread_sync;");
    __syncthreads();
    asm volatile("tcgen05.fence::after_thread_sync;");
    const uint32_t tm = tbase, tsf = tm + (uint32_t)N;   /* sums at columns 0.., scale columns after */
    const int nk = KB / BKB;
    /* stage s of k tile kt: A, B, scale chunks (A's then B's, NCH each per 128 rows) */
    auto load = [&](int kt, int s) {
        uint8_t *st = sm + s * stb;
        for (int c = tid; c < (BM + N) * (BKB / 16); c += NT) {
            const int r = c / (BKB / 16), q = c % (BKB / 16);
            const uint8_t *src = r < BM ? A + (m0 + r) * KB + (int64_t)kt * BKB + q * 16 : B + (n0 + r - BM) * KB + (int64_t)kt * BKB + q * 16;
            const int rr = r < BM ? r : r - BM;
            const uint32_t dst = s0 + s * stb + (r < BM ? 0 : sa_b) + (rr / 8) * 1024 + q * 128 + (rr % 8) * 16;
            asm volatile("cp.async.cg.shared.global [%0], [%1], 16;" ::"r"(dst), "l"(src));
        }
        for (int c = tid; c < NCH * (BM + N); c += NT) {   /* chunk h of rows r: the 4 scales of row r, k tile kt, chunk h */
            const int r = c / NCH, h = c % NCH;
            const uint8_t *src = r < BM ? SA + (m0 + r) * KS + (int64_t)kt * NCH * 4 + h * 4 : SB + (n0 + r - BM) * KS + (int64_t)kt * NCH * 4 + h * 4;
            const int rr = r < BM ? r : r - BM, blk = r < BM ? h : NCH + h * (N / 128) + rr / 128;
            const uint32_t dst = s0 + s * stb + sa_b + sb_b + blk * 512 + (rr % 32) * 16 + (rr % 128 / 32) * 4;
            asm volatile("cp.async.ca.shared.global [%0], [%1], 4;" ::"r"(dst), "l"(src));
        }
        (void)st;
    };
    /* one stage's mmas (thread 0): scales to TMEM first (columns of parity kt & 1) */
    auto issue = [&](int s, int kt, int first, int docp) {
        const uint32_t sa = s0 + s * stb, sbb = sa + sa_b, sc = sbb + sb_b;
        const uint32_t sfc = tsf + (uint32_t)((kt & 1) * NCH * 4 * (1 + N / 128));
        for (int h = 0; docp && h < NCH * (1 + N / 128); h++)
            asm volatile("tcgen05.cp.cta_group::1.32x128b.warpx4 [%0], %1;" ::"r"(sfc + h * 4), "l"(sdesc(sc + h * 512, 128, 128)));
        for (int j = 0; j < 4; j++) {
            const int ch = KIND == 3 ? j / 2 : KIND == 4 ? j : 0, id = KIND == 2 ? j : KIND == 3 ? (j % 2) * 2 : 0;
            mma(tm, sdesc(sa + j * 256, 128, 1024), sdesc(sbb + j * 256, 128, 1024), idesc(N, id, id), !first || j,
                sfc + ch * 4, sfc + NCH * 4 + ch * 4 * (N / 128));
        }
    };
    if (peak) {
        load(0, 0);
        asm volatile("cp.async.wait_all;" ::: "memory");
        asm volatile("fence.proxy.async.shared::cta;" ::: "memory");
        __syncthreads();
        if (tid == 0) {
            asm volatile("tcgen05.fence::after_thread_sync;");
            for (int i = 0; i < (peak < 0 ? -peak : peak); i++) issue(0, 0, i == 0, peak > 0 || i == 0);
            asm volatile("tcgen05.commit.cta_group::1.mbarrier::arrive::one.shared::cluster.b64 [%0];" ::"r"(smaddr(&bar[ST])));
        }
    } else {
        for (int kt = 0; kt < PD && kt < nk; kt++) { load(kt, kt); asm volatile("cp.async.commit_group;"); }
        for (int kt = 0; kt < nk; kt++) {
            const int s = kt % ST, kn = kt + PD;
            if (kn < nk) {
                if (kt >= ST - PD) mbar_wait(smaddr(&bar[kn % ST]), (uint32_t)((kt + PD - ST) / ST & 1));   /* the mmas of kt - 1 read that stage */
                load(kn, kn % ST);
            }
            asm volatile("cp.async.commit_group;");
            asm volatile("cp.async.wait_group %0;" ::"n"(PD) : "memory");
            asm volatile("fence.proxy.async.shared::cta;" ::: "memory");
            __syncthreads();
            if (tid == 0) {
                asm volatile("tcgen05.fence::after_thread_sync;");
                issue(s, kt, kt == 0, 1);
                asm volatile("tcgen05.commit.cta_group::1.mbarrier::arrive::one.shared::cluster.b64 [%0];" ::"r"(smaddr(&bar[s])));
            }
        }
        if (tid == 0) asm volatile("tcgen05.commit.cta_group::1.mbarrier::arrive::one.shared::cluster.b64 [%0];" ::"r"(smaddr(&bar[ST])));
    }
    mbar_wait(smaddr(&bar[ST]), 0);
    asm volatile("tcgen05.fence::after_thread_sync;");
    /* warp w: lanes 32 w .. (rows), 32 columns a load */
    for (int c0 = 0; c0 < N; c0 += 32) {
        uint32_t v[32];
        asm volatile("tcgen05.ld.sync.aligned.32x32b.x32.b32 {%0,%1,%2,%3,%4,%5,%6,%7,%8,%9,%10,%11,%12,%13,%14,%15,%16,%17,%18,%19,%20,%21,%22,%23,%24,%25,%26,%27,%28,%29,%30,%31}, [%32];"
                     : "=r"(v[0]), "=r"(v[1]), "=r"(v[2]), "=r"(v[3]), "=r"(v[4]), "=r"(v[5]), "=r"(v[6]), "=r"(v[7]), "=r"(v[8]), "=r"(v[9]), "=r"(v[10]),
                       "=r"(v[11]), "=r"(v[12]), "=r"(v[13]), "=r"(v[14]), "=r"(v[15]), "=r"(v[16]), "=r"(v[17]), "=r"(v[18]), "=r"(v[19]), "=r"(v[20]),
                       "=r"(v[21]), "=r"(v[22]), "=r"(v[23]), "=r"(v[24]), "=r"(v[25]), "=r"(v[26]), "=r"(v[27]), "=r"(v[28]), "=r"(v[29]), "=r"(v[30]), "=r"(v[31])
                     : "r"(tm + ((uint32_t)(w * 32) << 16) + (uint32_t)c0));
        asm volatile("tcgen05.wait::ld.sync.aligned;" ::: "memory");
        float *o = C + (m0 + w * 32 + l) * (int64_t)(gridDim.x * N) + n0 + c0;
        for (int j = 0; j < 32; j++) o[j] = __uint_as_float(v[j]);
    }
    asm volatile("tcgen05.fence::before_thread_sync;");
    __syncthreads();
    if (w == 0) asm volatile("tcgen05.dealloc.cta_group::1.sync.aligned.b32 %0, %1;" ::"r"(tm), "r"(ncol));
}

static float bf16f(uint16_t h) { uint32_t u = (uint32_t)h << 16; float f; memcpy(&f, &u, 4); return f; }
static float e4m3f(uint8_t c)
{
    const int s = c >> 7, e = c >> 3 & 15, m = c & 7;
    const float v = e ? ldexpf(1 + m / 8.f, e - 7) : ldexpf(m / 8.f, -6);
    return s ? -v : v;
}
static float e2m1f(int c) { static const float t[8] = {0, .5f, 1, 1.5f, 2, 3, 4, 6}; return c & 8 ? -t[c & 7] : t[c & 7]; }
static uint32_t rs = 12345;
static uint32_t rnd(void) { rs = rs * 1664525u + 1013904223u; return rs >> 8; }

int main(int argc, char **argv)
{
    const int N = argc > 1 ? atoi(argv[1]) : 128, M = argc > 2 ? atoi(argv[2]) : 128, K = argc > 3 ? atoi(argv[3]) : 1024, peak = argc > 4 ? atoi(argv[4]) : 0;
    const int gx = argc > 5 ? atoi(argv[5]) : 1;   /* column tiles (N each) */
    const int NN = N * gx, KB = KIND == 0 ? K * 2 : KIND <= 2 ? K : K / 2, KS = KIND == 4 ? K / 16 : K / 32;
    uint8_t *hA = (uint8_t *)malloc((size_t)M * KB), *hB = (uint8_t *)malloc((size_t)NN * KB), *hSA = (uint8_t *)malloc((size_t)M * (KS + 1)), *hSB = (uint8_t *)malloc((size_t)NN * (KS + 1));
    for (size_t i = 0; i < (size_t)M * KB; i++) hA[i] = (uint8_t)rnd();
    for (size_t i = 0; i < (size_t)NN * KB; i++) hB[i] = (uint8_t)rnd();
    if (KIND == 0) {   /* bf16 of small values: (r % 17 - 8) / 8 */
        for (size_t i = 0; i < (size_t)M * K; i++) { const float f = ((int)(rnd() % 17) - 8) / 8.f; uint32_t u; memcpy(&u, &f, 4); ((uint16_t *)hA)[i] = (uint16_t)(u >> 16); }
        for (size_t i = 0; i < (size_t)NN * K; i++) { const float f = ((int)(rnd() % 17) - 8) / 8.f; uint32_t u; memcpy(&u, &f, 4); ((uint16_t *)hB)[i] = (uint16_t)(u >> 16); }
    } else if (KIND <= 2) {   /* e4m3 of exponents 4..10, any sign / mantissa */
        for (size_t i = 0; i < (size_t)M * KB; i++) hA[i] = (uint8_t)((rnd() & 0x87) | (4 + rnd() % 7) << 3);
        for (size_t i = 0; i < (size_t)NN * KB; i++) hB[i] = (uint8_t)((rnd() & 0x87) | (4 + rnd() % 7) << 3);
    }
    for (size_t i = 0; i < (size_t)M * KS; i++) hSA[i] = (uint8_t)(124 + rnd() % 7);
    for (size_t i = 0; i < (size_t)NN * KS; i++) hSB[i] = (uint8_t)(124 + rnd() % 7);
    uint8_t *A, *B, *SA, *SB;
    float *C;
    cudaMalloc((void **)&A, (size_t)M * KB), cudaMalloc((void **)&B, (size_t)NN * KB), cudaMalloc((void **)&SA, (size_t)M * KS + 64), cudaMalloc((void **)&SB, (size_t)NN * KS + 64);
    cudaMalloc((void **)&C, (size_t)M * NN * 4);
    cudaMemcpy(A, hA, (size_t)M * KB, cudaMemcpyHostToDevice), cudaMemcpy(B, hB, (size_t)NN * KB, cudaMemcpyHostToDevice);
    cudaMemcpy(SA, hSA, (size_t)M * KS, cudaMemcpyHostToDevice), cudaMemcpy(SB, hSB, (size_t)NN * KS, cudaMemcpyHostToDevice);
    const int stb = BM * BKB + N * BKB + NCH * 512 * (1 + N / 128), smem = (peak != 0 ? 1 : ST) * stb + 1024;
    cudaFuncSetAttribute(k_tc5, cudaFuncAttributeMaxDynamicSharedMemorySize, smem);
    dim3 grid(gx, M / BM);
    k_tc5<<<grid, NT, smem>>>(A, B, SA, SB, C, N, KB, KS, peak);
    cudaError_t e = cudaGetLastError();
    if (e) { printf("launch: %s\n", cudaGetErrorString(e)); return 1; }
    e = cudaDeviceSynchronize();
    if (e) { printf("kernel: %s\n", cudaGetErrorString(e)); return 1; }
    cudaEvent_t t0, t1;
    cudaEventCreate(&t0), cudaEventCreate(&t1);
    const int reps = argc > 6 ? atoi(argv[6]) : 10;
    cudaEventRecord(t0, 0);
    for (int i = 0; i < reps; i++) k_tc5<<<grid, NT, smem>>>(A, B, SA, SB, C, N, KB, KS, peak);
    cudaEventRecord(t1, 0);
    cudaEventSynchronize(t1);
    float ms = 0;
    cudaEventElapsedTime(&ms, t0, t1);
    ms /= reps;
    const double kk = peak ? fabs((double)peak) * KPB : K, flop = 2.0 * M * NN * kk;
    int dev = 0, sms = 0, clk = 0;
    cudaDeviceGetAttribute(&sms, cudaDevAttrMultiProcessorCount, dev), cudaDeviceGetAttribute(&clk, cudaDevAttrClockRate, dev);
    const int ctas = gx * (M / BM), act = ctas < sms ? ctas : sms;
    printf("kind %d N %d M %d K %d peak %d ctas %d: %.4f ms, %.1f TFLOP/s, %.2f TFLOP/s per active SM (%d), %.0f flop/clk/SM at %d MHz\n", KIND, N, M, K, peak, ctas, ms,
           flop / ms / 1e9, flop / ms / 1e9 / act, act, flop / (ms * 1e-3) / act / (clk * 1e3), clk / 1000);
    if (peak) return 0;
    float *hC = (float *)malloc((size_t)M * NN * 4);
    cudaMemcpy(hC, C, (size_t)M * NN * 4, cudaMemcpyDeviceToHost);
    double maxe = 0, maxv = 0;
    int bad = 0;
    for (int m = 0; m < M; m++)
        for (int n = 0; n < NN; n += (NN > 256 ? 7 : 1)) {
            double s = 0, sab = 0;
            for (int k = 0; k < K; k++) {
                double a, b;
                if (KIND == 0) a = bf16f(((uint16_t *)hA)[(size_t)m * K + k]), b = bf16f(((uint16_t *)hB)[(size_t)n * K + k]);
                else if (KIND <= 2) a = e4m3f(hA[(size_t)m * K + k]), b = e4m3f(hB[(size_t)n * K + k]);
                else a = e2m1f(hA[(size_t)m * KB + k / 2] >> (k & 1) * 4 & 15), b = e2m1f(hB[(size_t)n * KB + k / 2] >> (k & 1) * 4 & 15);
                if (KIND >= 2) {
                    const int v = KIND == 4 ? 16 : 32;
                    a *= ldexp(1, hSA[(size_t)m * KS + k / v] - 127), b *= ldexp(1, hSB[(size_t)n * KS + k / v] - 127);
                }
                s += a * b, sab += fabs(a * b);
            }
            const double g = hC[(size_t)m * NN + n], er = fabs(g - s);
            if (fabs(s) > maxv) maxv = fabs(s);
            if (er > maxe) maxe = er;
            if (er > 1e-3 * (1 + fabs(s)) && er > 2e-6 * sab && bad++ < 5) printf("  C[%d][%d] = %g, want %g\n", m, n, g, s);
        }
    printf("%s: max err %g (max |C| %g), %d bad\n", bad ? "FAIL" : "ok", maxe, maxv, bad);
    return bad != 0;
}

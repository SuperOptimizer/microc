/* cuda/tests/tc5/tmp.cu (cuda/tests/tc5.sh; on the CPU with CM = CN = CL = 1): a persistent tcgen05 GEMM (bf16 KIND 0, e4m3 KIND 1): C [M][NN] = A [M][K] B [NN][K]^T, tiles 128 x N, clusters of
   CM x CN CTAs (CM row blocks x CN column blocks) whose A / B tiles TMA multicasts (each CTA loads 1 / CN of its A rows, 1 / CM
   of its B rows); one CTA an SM walks the cluster tiles (grouped by GROUPM). Warps: 0 the loads (lane 0), 1 the mmas (lane 0),
   2..5 the epilogue; two accumulators of N columns in tensor memory, so a tile's epilogue overlaps the next one's mmas.
   ST stages of 128 bytes of K a row (4 mmas). usage: tmp N M K gx [reps] [ctas] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <cuda_runtime.h>

#ifndef KIND
#define KIND 0
#endif
#ifndef GROUPM
#define GROUPM 8
#endif
#ifndef CM
#define CM 2
#endif
#ifndef CN
#define CN 1
#endif
#ifndef CL
#define CL 2
#endif
#ifndef ST
#define ST 4
#endif
enum { BM = 128, BKB = 128, NT = 192 };
#if KIND == 0
#define MMAKIND "f16"
#else
#define MMAKIND "f8f6f4"
#endif
typedef struct __align__(64) { uint64_t w[16]; } tmap_t;

__device__ __forceinline__ uint32_t smaddr(const void *p) { return (uint32_t)__cvta_generic_to_shared(p); }
__device__ __forceinline__ uint64_t sdesc(uint32_t a) { return (uint64_t)((a >> 4) & 0x3fff) | 1ull << 16 | 64ull << 32 | 1ull << 46 | 2ull << 61; }
__device__ __forceinline__ void mbar_wait(uint32_t a, uint32_t ph)
{
    uint32_t ok;
    do asm volatile("{\n .reg .pred p;\n mbarrier.try_wait.parity.shared::cta.b64 p, [%1], %2;\n selp.u32 %0, 1, 0, p;\n}" : "=r"(ok) : "r"(a), "r"(ph) : "memory");
    while (!ok);
}
__host__ __device__ uint32_t idesc(int n)
{
    uint32_t d = (uint32_t)(n >> 3) << 17 | (uint32_t)(BM >> 4) << 24 | 1u << 4;
#if KIND == 0
    d |= 1u << 7 | 1u << 10;
#endif
    return d;
}
/* cluster tile t (of nMc x nNc, grouped by GROUPM rows) */
__device__ __forceinline__ void tile_of(int t, int nMc, int nNc, int *mbc, int *nbc)
{
    const int gm = GROUPM < nMc ? GROUPM : nMc, grp = t / (gm * nNc), f0 = grp * gm, gsz = nMc - f0 < gm ? nMc - f0 : gm;
    *mbc = f0 + (t % (gm * nNc)) % gsz, *nbc = (t % (gm * nNc)) / gsz;
}

__global__ void __cluster_dims__(CL, 1, 1) __launch_bounds__(NT, 1) k_tmp(const tmap_t *ta, const tmap_t *tb, float *C, int N, int nk, int nM, int nN)
{
    extern __shared__ __align__(1024) uint8_t smraw[];
    __shared__ __align__(8) uint64_t full[ST], empty[ST], accf[2], acce[2];
    __shared__ uint32_t tbase;
    uint8_t *sm = (uint8_t *)(((uintptr_t)smraw + 1023) & ~(uintptr_t)1023);
    const int tid = threadIdx.x, w = tid >> 5, l = tid & 31;
    const int sa_b = BM * BKB, sb_b = N * BKB, stb = sa_b + sb_b;
    const uint32_t s0 = smaddr(sm);
    const int ncol = 2 * N <= 256 ? 256 : 512;
    if (w == 0) {
        asm volatile("tcgen05.alloc.cta_group::1.sync.aligned.shared::cta.b32 [%0], %1;" ::"r"(smaddr(&tbase)), "r"(ncol));
        asm volatile("tcgen05.relinquish_alloc_permit.cta_group::1.sync.aligned;");
    }
    if (tid == 0) {
        for (int i = 0; i < ST; i++) {
            asm volatile("mbarrier.init.shared::cta.b64 [%0], 1;" ::"r"(smaddr(&full[i])));
            asm volatile("mbarrier.init.shared::cta.b64 [%0], %1;" ::"r"(smaddr(&empty[i])), "r"(CM + CN - 1));
        }
        for (int i = 0; i < 2; i++) {
            asm volatile("mbarrier.init.shared::cta.b64 [%0], 1;" ::"r"(smaddr(&accf[i])));
            asm volatile("mbarrier.init.shared::cta.b64 [%0], 128;" ::"r"(smaddr(&acce[i])));
        }
        asm volatile("fence.mbarrier_init.release.cluster;");
    }
    asm volatile("tcgen05.fence::before_thread_sync;");
    asm volatile("barrier.cluster.arrive.release.aligned;\nbarrier.cluster.wait.acquire.aligned;" ::: "memory");
    asm volatile("tcgen05.fence::after_thread_sync;");
    uint32_t rank;
    asm volatile("mov.u32 %0, %%cluster_ctarank;" : "=r"(rank));
    const int rm = (int)rank % CM, rn = (int)rank / CM;
    uint16_t rowg = 0, colg = 0;
    for (int j = 0; j < CN; j++) rowg |= (uint16_t)(1u << (rm + CM * j));
    for (int i = 0; i < CM; i++) colg |= (uint16_t)(1u << (i + CM * rn));
    const int nMc = nM / CM, nNc = nN / CN, ntiles = nMc * nNc, cid = blockIdx.x / CL, ncl = gridDim.x / CL;
    const int ar = BM / CN, br = N / CM;
    const uint32_t tm = tbase;
    if (tid == 0) {   /* the loads: the stage ring runs on across tiles */
        int it = 0;
        for (int t = cid; t < ntiles; t += ncl) {
            int mbc, nbc;
            tile_of(t, nMc, nNc, &mbc, &nbc);
            const int mb = mbc * CM + rm, nb = nbc * CN + rn;
            for (int kt = 0; kt < nk; kt++, it++) {
                const int s = it % ST;
                if (it >= ST) mbar_wait(smaddr(&empty[s]), (uint32_t)((it / ST - 1) & 1));
                const uint32_t st = s0 + s * stb, fb = smaddr(&full[s]);
                asm volatile("mbarrier.arrive.expect_tx.shared::cta.b64 _, [%0], %1;" ::"r"(fb), "r"(sa_b + sb_b));
                if (CN == 1)
                    asm volatile("cp.async.bulk.tensor.2d.shared::cluster.global.mbarrier::complete_tx::bytes [%0], [%1, {%2, %3}], [%4];"
                                 ::"r"(st), "l"(ta), "r"(kt * BKB), "r"(mb * BM), "r"(fb) : "memory");
                else
                    asm volatile("cp.async.bulk.tensor.2d.shared::cluster.global.mbarrier::complete_tx::bytes.multicast::cluster [%0], [%1, {%2, %3}], [%4], %5;"
                                 ::"r"(st + rn * ar * BKB), "l"(ta), "r"(kt * BKB), "r"(mb * BM + rn * ar), "r"(fb), "h"(rowg) : "memory");
                if (CM == 1)
                    asm volatile("cp.async.bulk.tensor.2d.shared::cluster.global.mbarrier::complete_tx::bytes [%0], [%1, {%2, %3}], [%4];"
                                 ::"r"(st + sa_b), "l"(tb), "r"(kt * BKB), "r"(nb * N), "r"(fb) : "memory");
                else
                    asm volatile("cp.async.bulk.tensor.2d.shared::cluster.global.mbarrier::complete_tx::bytes.multicast::cluster [%0], [%1, {%2, %3}], [%4], %5;"
                                 ::"r"(st + sa_b + rm * br * BKB), "l"(tb), "r"(kt * BKB), "r"(nb * N + rm * br), "r"(fb), "h"(colg) : "memory");
            }
        }
    } else if (tid == 32) {   /* the mmas: tile j into accumulator j % 2, once the epilogue has emptied it */
        int it = 0, j = 0;
        for (int t = cid; t < ntiles; t += ncl, j++) {
            const int a = j & 1;
            if (j >= 2) mbar_wait(smaddr(&acce[a]), (uint32_t)((j / 2 - 1) & 1));
            asm volatile("tcgen05.fence::after_thread_sync;");
            const uint32_t d = tm + (uint32_t)(a * N);
            for (int kt = 0; kt < nk; kt++, it++) {
                const int s = it % ST;
                mbar_wait(smaddr(&full[s]), (uint32_t)((it / ST) & 1));
                asm volatile("tcgen05.fence::after_thread_sync;");
                const uint32_t sa = s0 + s * stb, sbb = sa + sa_b;
                for (int q = 0; q < 4; q++)
                    asm volatile("{\n .reg .pred p;\n setp.ne.b32 p, %4, 0;\n tcgen05.mma.cta_group::1.kind::" MMAKIND " [%0], %1, %2, %3, p;\n}"
                                 ::"r"(d), "l"(sdesc(sa + q * 32)), "l"(sdesc(sbb + q * 32)), "r"(idesc(N)), "r"(kt || q));
                if (CL == 1)
                    asm volatile("tcgen05.commit.cta_group::1.mbarrier::arrive::one.shared::cluster.b64 [%0];" ::"r"(smaddr(&empty[s])));
                else
                    asm volatile("tcgen05.commit.cta_group::1.mbarrier::arrive::one.shared::cluster.multicast::cluster.b64 [%0], %1;" ::"r"(smaddr(&empty[s])), "h"((uint16_t)(rowg | colg)));
            }
            asm volatile("tcgen05.commit.cta_group::1.mbarrier::arrive::one.shared::cluster.b64 [%0];" ::"r"(smaddr(&accf[a])));
        }
    } else if (w >= 2) {   /* the epilogue: warp w reads lanes 32 (w % 4) .. */
        const int lg = w & 3;
        int j = 0;
        for (int t = cid; t < ntiles; t += ncl, j++) {
            int mbc, nbc;
            tile_of(t, nMc, nNc, &mbc, &nbc);
            const int mb = mbc * CM + rm, nb = nbc * CN + rn, a = j & 1;
            mbar_wait(smaddr(&accf[a]), (uint32_t)((j / 2) & 1));
            asm volatile("tcgen05.fence::after_thread_sync;");
            float *crow = C + ((int64_t)mb * BM + lg * 32 + l) * (int64_t)(nN * N) + (int64_t)nb * N;
            for (int c0 = 0; c0 < N; c0 += 32) {
                uint32_t v[32];
                asm volatile("tcgen05.ld.sync.aligned.32x32b.x32.b32 {%0,%1,%2,%3,%4,%5,%6,%7,%8,%9,%10,%11,%12,%13,%14,%15,%16,%17,%18,%19,%20,%21,%22,%23,%24,%25,%26,%27,%28,%29,%30,%31}, [%32];"
                             : "=r"(v[0]), "=r"(v[1]), "=r"(v[2]), "=r"(v[3]), "=r"(v[4]), "=r"(v[5]), "=r"(v[6]), "=r"(v[7]), "=r"(v[8]), "=r"(v[9]), "=r"(v[10]),
                               "=r"(v[11]), "=r"(v[12]), "=r"(v[13]), "=r"(v[14]), "=r"(v[15]), "=r"(v[16]), "=r"(v[17]), "=r"(v[18]), "=r"(v[19]), "=r"(v[20]),
                               "=r"(v[21]), "=r"(v[22]), "=r"(v[23]), "=r"(v[24]), "=r"(v[25]), "=r"(v[26]), "=r"(v[27]), "=r"(v[28]), "=r"(v[29]), "=r"(v[30]), "=r"(v[31])
                             : "r"(tm + ((uint32_t)(lg * 32) << 16) + (uint32_t)(a * N + c0)));
                asm volatile("tcgen05.wait::ld.sync.aligned;" ::: "memory");
                float4 *o = (float4 *)(crow + c0);
                for (int q = 0; q < 8; q++) o[q] = make_float4(__uint_as_float(v[4 * q]), __uint_as_float(v[4 * q + 1]), __uint_as_float(v[4 * q + 2]), __uint_as_float(v[4 * q + 3]));
            }
            asm volatile("tcgen05.fence::before_thread_sync;");
            asm volatile("mbarrier.arrive.shared::cta.b64 _, [%0];" ::"r"(smaddr(&acce[a])) : "memory");
        }
    }
    asm volatile("tcgen05.fence::before_thread_sync;");
    __syncthreads();
    asm volatile("barrier.cluster.arrive.release.aligned;\nbarrier.cluster.wait.acquire.aligned;" ::: "memory");
    if (w == 0) asm volatile("tcgen05.dealloc.cta_group::1.sync.aligned.b32 %0, %1;" ::"r"(tm), "r"(ncol));
}

static float bf16f(uint16_t h) { uint32_t u = (uint32_t)h << 16; float f; memcpy(&f, &u, 4); return f; }
static float e4m3f(uint8_t c)
{
    const int s = c >> 7, e = c >> 3 & 15, m = c & 7;
    const float v = e ? ldexpf(1 + m / 8.f, e - 7) : ldexpf(m / 8.f, -6);
    return s ? -v : v;
}
static uint32_t rs = 12345;
static uint32_t rnd(void) { rs = rs * 1664525u + 1013904223u; return rs >> 8; }
typedef int (*encode_t)(void *, int, unsigned, void *, const uint64_t *, const uint64_t *, const unsigned *, const unsigned *, int, int, int, int);
static void mk_tmap(encode_t enc, tmap_t *m, void *g, uint64_t rows, uint64_t kb, unsigned box_rows)
{
    uint64_t dim[2] = {kb, rows}, str[1] = {kb};
    unsigned box[2] = {BKB, box_rows}, es[2] = {1, 1};
    int r = enc(m, 0 /* UINT8 */, 2, g, dim, str, box, es, 0, 3 /* 128B swizzle */, 2, 0);
    if (r) { printf("cuTensorMapEncodeTiled: %d\n", r); exit(1); }
}

int main(int argc, char **argv)
{
    const int N = argc > 1 ? atoi(argv[1]) : 256, M = argc > 2 ? atoi(argv[2]) : 256, K = argc > 3 ? atoi(argv[3]) : 1024, gx = argc > 4 ? atoi(argv[4]) : 2,
              reps = argc > 5 ? atoi(argv[5]) : 10;
    const int NN = N * gx, KB = KIND == 0 ? K * 2 : K, nk = KB / BKB;
    if ((M / BM) % CM || gx % CN) { printf("the row blocks (%d) must divide by CM %d, the column blocks (%d) by CN %d\n", M / BM, CM, gx, CN); return 1; }
    uint8_t *hA = (uint8_t *)malloc((size_t)M * KB), *hB = (uint8_t *)malloc((size_t)NN * KB);
    if (KIND == 0) {
        for (size_t i = 0; i < (size_t)M * K; i++) { const float f = ((int)(rnd() % 17) - 8) / 8.f; uint32_t u; memcpy(&u, &f, 4); ((uint16_t *)hA)[i] = (uint16_t)(u >> 16); }
        for (size_t i = 0; i < (size_t)NN * K; i++) { const float f = ((int)(rnd() % 17) - 8) / 8.f; uint32_t u; memcpy(&u, &f, 4); ((uint16_t *)hB)[i] = (uint16_t)(u >> 16); }
    } else {
        for (size_t i = 0; i < (size_t)M * KB; i++) hA[i] = (uint8_t)((rnd() & 0x87) | (4 + rnd() % 7) << 3);
        for (size_t i = 0; i < (size_t)NN * KB; i++) hB[i] = (uint8_t)((rnd() & 0x87) | (4 + rnd() % 7) << 3);
    }
    uint8_t *A, *B;
    float *C;
    tmap_t hm[2], *dm;
    cudaMalloc((void **)&A, (size_t)M * KB), cudaMalloc((void **)&B, (size_t)NN * KB), cudaMalloc((void **)&C, (size_t)M * NN * 4), cudaMalloc((void **)&dm, sizeof hm);
    cudaMemcpy(A, hA, (size_t)M * KB, cudaMemcpyHostToDevice), cudaMemcpy(B, hB, (size_t)NN * KB, cudaMemcpyHostToDevice);
    encode_t enc = 0;
    cudaDriverEntryPointQueryResult qr;
    if (cudaGetDriverEntryPointByVersion("cuTensorMapEncodeTiled", (void **)&enc, 12000, cudaEnableDefault, &qr) || !enc) { printf("no cuTensorMapEncodeTiled\n"); return 1; }
    mk_tmap(enc, &hm[0], A, M, KB, BM / CN);
    mk_tmap(enc, &hm[1], B, NN, KB, N / CM);
    cudaMemcpy(dm, hm, sizeof hm, cudaMemcpyHostToDevice);
    const int smem = ST * (BM + N) * BKB + 1024;
    cudaFuncSetAttribute(k_tmp, cudaFuncAttributeMaxDynamicSharedMemorySize, smem);
    int sms = 0, clk = 0;
    cudaDeviceGetAttribute(&sms, cudaDevAttrMultiProcessorCount, 0), cudaDeviceGetAttribute(&clk, cudaDevAttrClockRate, 0);
    const int tiles = (M / BM) * gx, want = argc > 6 ? atoi(argv[6]) : sms;
    int ctas = (want < tiles ? want : tiles) / CL * CL;
    if (ctas < CL) ctas = CL;
    k_tmp<<<ctas, NT, smem>>>(dm, dm + 1, C, N, nk, M / BM, gx);
    cudaError_t e = cudaDeviceSynchronize();
    if (e) { printf("kernel: %s\n", cudaGetErrorString(e)); return 1; }
    cudaEvent_t t0, t1;
    cudaEventCreate(&t0), cudaEventCreate(&t1);
    cudaEventRecord(t0, 0);
    for (int i = 0; i < reps; i++) k_tmp<<<ctas, NT, smem>>>(dm, dm + 1, C, N, nk, M / BM, gx);
    cudaEventRecord(t1, 0);
    cudaEventSynchronize(t1);
    float ms = 0;
    cudaEventElapsedTime(&ms, t0, t1);
    ms /= reps;
    const double flop = 2.0 * M * NN * (double)K;
    const int act = ctas < sms ? ctas : sms;
    printf("tmp %dx%d kind %d N %d M %d K %d ctas %d stages %d: %.4f ms, %.1f TFLOP/s, %.2f TFLOP/s per SM (%d), %.0f flop/clk/SM at %d MHz\n", CM, CN, KIND, N, M, K, ctas,
           ST, ms, flop / ms / 1e9, flop / ms / 1e9 / act, act, flop / (ms * 1e-3) / act / (clk * 1e3), clk / 1000);
    float *hC = (float *)malloc((size_t)M * NN * 4);
    cudaMemcpy(hC, C, (size_t)M * NN * 4, cudaMemcpyDeviceToHost);
    int bad = 0;
    double maxe = 0;
    for (int m = 0; m < M; m += (M > 256 ? 13 : 1))
        for (int n = 0; n < NN; n += (NN > 256 ? 37 : 1)) {
            double s = 0;
            for (int k = 0; k < K; k++) {
                const double a = KIND == 0 ? bf16f(((uint16_t *)hA)[(size_t)m * K + k]) : e4m3f(hA[(size_t)m * K + k]);
                const double b = KIND == 0 ? bf16f(((uint16_t *)hB)[(size_t)n * K + k]) : e4m3f(hB[(size_t)n * K + k]);
                s += a * b;
            }
            const double g = hC[(size_t)m * NN + n], er = fabs(g - s);
            if (er > maxe) maxe = er;
            if (er > 1e-3 * (1 + fabs(s)) && bad++ < 5) printf("  C[%d][%d] = %g, want %g\n", m, n, g, s);
        }
    printf("%s: max err %g, %d bad\n", bad ? "FAIL" : "ok", maxe, bad);
    return bad != 0;
}

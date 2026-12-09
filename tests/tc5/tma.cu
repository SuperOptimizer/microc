/* tests/tc5/tma.cu (a GPU program: sm_100a / sm_103a; TMA does not run on the CPU): tcgen05 GEMM fed by TMA (cp.async.bulk.tensor, 128-byte swizzle) and mbarriers, warp-specialized:
   warp 0 lane 0 loads (TMA for A and B, a 1-D bulk copy for the scale chunks), warp 1 lane 0 issues the mmas, all 4
   warps read the sums out of tensor memory at the end. KIND as in tc5.cu (0 bf16, 1 e4m3, 2 mxf8f6f4, 3 mxf4,
   4 mxf4nvf4). A stage: 128 bytes of K a row (4 mmas). Scale factors prepacked on the host in the chunk layout (row
   block of 128, k tile, chunk: 512 bytes, byte (r % 32) 16 + (r / 32) 4 + j).
   usage: tma KIND-built N M K gx [reps] */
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
#define GROUPM 4
#endif
#ifndef ST
#define ST 4
#endif
enum { BM = 128, BKB = 128, NT = 128 };
#define NCH (KIND == 2 ? 1 : KIND == 3 ? 2 : KIND == 4 ? 4 : 0)
typedef struct __align__(64) { uint64_t w[16]; } tmap_t;

__device__ __forceinline__ uint32_t smaddr(const void *p) { return (uint32_t)__cvta_generic_to_shared(p); }
__device__ __forceinline__ uint64_t sdesc(uint32_t a, uint32_t lbo, uint32_t sbo, int sw)
{
    return (uint64_t)((a >> 4) & 0x3fff) | (uint64_t)((lbo >> 4) & 0x3fff) << 16 | (uint64_t)((sbo >> 4) & 0x3fff) << 32 | 1ull << 46 | (uint64_t)sw << 61;
}
__device__ __forceinline__ void mbar_wait(uint32_t a, uint32_t ph)
{
    uint32_t ok;
    do asm volatile("{\n .reg .pred p;\n mbarrier.try_wait.parity.shared::cta.b64 p, [%1], %2;\n selp.u32 %0, 1, 0, p;\n}" : "=r"(ok) : "r"(a), "r"(ph) : "memory");
    while (!ok);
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
__host__ __device__ uint32_t idesc(int n, int asf, int bsf)
{
    uint32_t d = (uint32_t)(n >> 3) << 17 | (uint32_t)(BM >> 4) << 24;
#if KIND == 0
    d |= 1u << 4 | 1u << 7 | 1u << 10;
#elif KIND == 1
    d |= 1u << 4;
#elif KIND == 2
    d |= 1u << 23 | (uint32_t)bsf << 4 | (uint32_t)asf << 29;
#else
    d |= 1u << 7 | 1u << 10 | 1u << 23 | (uint32_t)bsf << 4 | (uint32_t)asf << 29;
#endif
    return d;
}

/* C [M][N gx] = A [M][K] B [N gx][K]^T; SA / SB prepacked chunks [row block][k tile][NCH][512] */
__global__ void __launch_bounds__(NT) k_tma(const tmap_t *ta, const tmap_t *tb, const uint8_t *SA, const uint8_t *SB, float *C, int N, int nk)
{
    extern __shared__ __align__(1024) uint8_t smraw[];
    __shared__ __align__(8) uint64_t full[ST], empty[ST], done;
    __shared__ uint32_t tbase;
    uint8_t *sm = (uint8_t *)(((uintptr_t)smraw + 1023) & ~(uintptr_t)1023);
    const int tid = threadIdx.x, w = tid >> 5, l = tid & 31;
    const int sa_b = BM * BKB, sb_b = N * BKB, nbb = N / 128 > 0 ? N / 128 : 1, sc_b = NCH * 512 * (1 + nbb), stb = (sa_b + sb_b + sc_b + 1023) / 1024 * 1024;
    const uint32_t s0 = smaddr(sm);
    const int nsfc = NCH * 4 * (1 + nbb), ncol0 = N + 2 * nsfc, ncol = ncol0 <= 32 ? 32 : ncol0 <= 64 ? 64 : ncol0 <= 128 ? 128 : ncol0 <= 256 ? 256 : 512;
    if (w == 0) {
        asm volatile("tcgen05.alloc.cta_group::1.sync.aligned.shared::cta.b32 [%0], %1;" ::"r"(smaddr(&tbase)), "r"(ncol));
        asm volatile("tcgen05.relinquish_alloc_permit.cta_group::1.sync.aligned;");
    }
    if (tid == 0) {
        for (int i = 0; i < ST; i++) {
            asm volatile("mbarrier.init.shared::cta.b64 [%0], 1;" ::"r"(smaddr(&full[i])));
            asm volatile("mbarrier.init.shared::cta.b64 [%0], 1;" ::"r"(smaddr(&empty[i])));
        }
        asm volatile("mbarrier.init.shared::cta.b64 [%0], 1;" ::"r"(smaddr(&done)));
        asm volatile("fence.mbarrier_init.release.cluster;");
    }
    asm volatile("tcgen05.fence::before_thread_sync;");
    __syncthreads();
    asm volatile("tcgen05.fence::after_thread_sync;");
    const uint32_t tm = tbase, tsf = tm + (uint32_t)N;
    /* grouped order: GM row blocks at a time walk the column blocks (the tiles a wave runs share their A and B in L2) */
    const int nM = gridDim.y, nN = gridDim.x, id = blockIdx.y * nN + blockIdx.x, gm = GROUPM < nM ? GROUPM : nM, grp = id / (gm * nN), f0 = grp * gm, gsz = nM - f0 < gm ? nM - f0 : gm;
    const int mb = f0 + (id % (gm * nN)) % gsz, nb = (id % (gm * nN)) / gsz;
    if (tid == 0) {   /* the loads */
        for (int kt = 0; kt < nk; kt++) {
            const int s = kt % ST;
            if (kt >= ST) mbar_wait(smaddr(&empty[s]), (uint32_t)((kt / ST - 1) & 1));
            const uint32_t st = s0 + s * stb, fb = smaddr(&full[s]);
            asm volatile("mbarrier.arrive.expect_tx.shared::cta.b64 _, [%0], %1;" ::"r"(fb), "r"(sa_b + sb_b + sc_b));
            asm volatile("cp.async.bulk.tensor.2d.shared::cluster.global.mbarrier::complete_tx::bytes [%0], [%1, {%2, %3}], [%4];"
                         ::"r"(st), "l"(ta), "r"(kt * BKB), "r"(mb * BM), "r"(fb) : "memory");
            asm volatile("cp.async.bulk.tensor.2d.shared::cluster.global.mbarrier::complete_tx::bytes [%0], [%1, {%2, %3}], [%4];"
                         ::"r"(st + sa_b), "l"(tb), "r"(kt * BKB), "r"(nb * N), "r"(fb) : "memory");
            if (NCH) {
                asm volatile("cp.async.bulk.shared::cluster.global.mbarrier::complete_tx::bytes [%0], [%1], %2, [%3];"
                             ::"r"(st + sa_b + sb_b), "l"(SA + ((int64_t)mb * nk + kt) * NCH * 512), "r"(NCH * 512), "r"(fb) : "memory");
                for (int h = 0; h < nbb; h++)
                    asm volatile("cp.async.bulk.shared::cluster.global.mbarrier::complete_tx::bytes [%0], [%1], %2, [%3];"
                                 ::"r"(st + sa_b + sb_b + (1 + h) * NCH * 512), "l"(SB + ((int64_t)(nb * nbb + h) * nk + kt) * NCH * 512), "r"(NCH * 512), "r"(fb) : "memory");
            }
        }
    } else if (tid == 32) {   /* the mmas */
        for (int kt = 0; kt < nk; kt++) {
            const int s = kt % ST;
            mbar_wait(smaddr(&full[s]), (uint32_t)((kt / ST) & 1));
            asm volatile("tcgen05.fence::after_thread_sync;");
            const uint32_t sa = s0 + s * stb, sbb = sa + sa_b, sc = sbb + sb_b, sfc = tsf + (uint32_t)((kt & 1) * nsfc);
            /* scale chunks: A's NCH, then per chunk h B's halves (columns: A at sfc + 4 h, B at sfc + 4 NCH + 4 (h nbb + half)) */
            for (int h = 0; h < NCH; h++) {
                asm volatile("tcgen05.cp.cta_group::1.32x128b.warpx4 [%0], %1;" ::"r"(sfc + h * 4), "l"(sdesc(sc + h * 512, 128, 128, 0)));
                for (int q = 0; q < nbb; q++)
                    asm volatile("tcgen05.cp.cta_group::1.32x128b.warpx4 [%0], %1;" ::"r"(sfc + NCH * 4 + (h * nbb + q) * 4), "l"(sdesc(sc + (1 + q) * NCH * 512 + h * 512, 128, 128, 0)));
            }
            for (int j = 0; j < 4; j++) {
                const int ch = KIND == 3 ? j / 2 : KIND == 4 ? j : 0, id = KIND == 2 ? j : KIND == 3 ? (j % 2) * 2 : 0;
                mma(tm, sdesc(sa + j * 32, 16, 1024, 2), sdesc(sbb + j * 32, 16, 1024, 2), idesc(N, id, id), kt || j, sfc + ch * 4, sfc + NCH * 4 + ch * 4 * nbb);
            }
            asm volatile("tcgen05.commit.cta_group::1.mbarrier::arrive::one.shared::cluster.b64 [%0];" ::"r"(smaddr(&empty[s])));
        }
        asm volatile("tcgen05.commit.cta_group::1.mbarrier::arrive::one.shared::cluster.b64 [%0];" ::"r"(smaddr(&done)));
    }
    __syncthreads();   /* (the CPU's run time runs the mmas when issued: every wait below is on a phase done before) */
    mbar_wait(smaddr(&done), 0);
    asm volatile("tcgen05.fence::after_thread_sync;");
    for (int c0 = 0; c0 < N; c0 += 32) {
        uint32_t v[32];
        asm volatile("tcgen05.ld.sync.aligned.32x32b.x32.b32 {%0,%1,%2,%3,%4,%5,%6,%7,%8,%9,%10,%11,%12,%13,%14,%15,%16,%17,%18,%19,%20,%21,%22,%23,%24,%25,%26,%27,%28,%29,%30,%31}, [%32];"
                     : "=r"(v[0]), "=r"(v[1]), "=r"(v[2]), "=r"(v[3]), "=r"(v[4]), "=r"(v[5]), "=r"(v[6]), "=r"(v[7]), "=r"(v[8]), "=r"(v[9]), "=r"(v[10]),
                       "=r"(v[11]), "=r"(v[12]), "=r"(v[13]), "=r"(v[14]), "=r"(v[15]), "=r"(v[16]), "=r"(v[17]), "=r"(v[18]), "=r"(v[19]), "=r"(v[20]),
                       "=r"(v[21]), "=r"(v[22]), "=r"(v[23]), "=r"(v[24]), "=r"(v[25]), "=r"(v[26]), "=r"(v[27]), "=r"(v[28]), "=r"(v[29]), "=r"(v[30]), "=r"(v[31])
                     : "r"(tm + ((uint32_t)(w * 32) << 16) + (uint32_t)c0));
        asm volatile("tcgen05.wait::ld.sync.aligned;" ::: "memory");
        float4 *o = (float4 *)(C + ((int64_t)mb * BM + w * 32 + l) * (int64_t)(gridDim.x * N) + (int64_t)nb * N + c0);
        for (int j = 0; j < 8; j++) o[j] = make_float4(__uint_as_float(v[4 * j]), __uint_as_float(v[4 * j + 1]), __uint_as_float(v[4 * j + 2]), __uint_as_float(v[4 * j + 3]));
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
    const int N = argc > 1 ? atoi(argv[1]) : 128, M = argc > 2 ? atoi(argv[2]) : 128, K = argc > 3 ? atoi(argv[3]) : 1024, gx = argc > 4 ? atoi(argv[4]) : 1, reps = argc > 5 ? atoi(argv[5]) : 10;
    const int NN = N * gx, KB = KIND == 0 ? K * 2 : KIND <= 2 ? K : K / 2, KS = KIND == 4 ? K / 16 : K / 32, nk = KB / BKB;
    uint8_t *hA = (uint8_t *)malloc((size_t)M * KB), *hB = (uint8_t *)malloc((size_t)NN * KB), *hSA = (uint8_t *)malloc((size_t)M * KS + 1), *hSB = (uint8_t *)malloc((size_t)NN * KS + 1);
    for (size_t i = 0; i < (size_t)M * KB; i++) hA[i] = (uint8_t)rnd();
    for (size_t i = 0; i < (size_t)NN * KB; i++) hB[i] = (uint8_t)rnd();
    if (KIND == 0) {
        for (size_t i = 0; i < (size_t)M * K; i++) { const float f = ((int)(rnd() % 17) - 8) / 8.f; uint32_t u; memcpy(&u, &f, 4); ((uint16_t *)hA)[i] = (uint16_t)(u >> 16); }
        for (size_t i = 0; i < (size_t)NN * K; i++) { const float f = ((int)(rnd() % 17) - 8) / 8.f; uint32_t u; memcpy(&u, &f, 4); ((uint16_t *)hB)[i] = (uint16_t)(u >> 16); }
    } else if (KIND <= 2) {
        for (size_t i = 0; i < (size_t)M * KB; i++) hA[i] = (uint8_t)((rnd() & 0x87) | (4 + rnd() % 7) << 3);
        for (size_t i = 0; i < (size_t)NN * KB; i++) hB[i] = (uint8_t)((rnd() & 0x87) | (4 + rnd() % 7) << 3);
    }
    for (size_t i = 0; i < (size_t)M * KS; i++) hSA[i] = (uint8_t)(124 + rnd() % 7);
    for (size_t i = 0; i < (size_t)NN * KS; i++) hSB[i] = (uint8_t)(124 + rnd() % 7);
    /* the chunks: [row block of 128][k tile][NCH][512] */
    const int nck = NCH ? NCH : 1;
    uint8_t *pSA = (uint8_t *)calloc((size_t)(M / 128) * nk * nck * 512, 1), *pSB = (uint8_t *)calloc((size_t)(NN / 128 + 1) * nk * nck * 512, 1);
    for (int r = 0; r < M && NCH; r++)
        for (int s = 0; s < KS; s++) {
            const int kt = s / (4 * NCH), h = s / 4 % NCH, j = s % 4;
            pSA[(((size_t)(r / 128) * nk + kt) * NCH + h) * 512 + (r % 32) * 16 + (r % 128 / 32) * 4 + j] = hSA[(size_t)r * KS + s];
        }
    for (int r = 0; r < NN && NCH; r++)
        for (int s = 0; s < KS; s++) {
            const int kt = s / (4 * NCH), h = s / 4 % NCH, j = s % 4;
            pSB[(((size_t)(r / 128) * nk + kt) * NCH + h) * 512 + (r % 32) * 16 + (r % 128 / 32) * 4 + j] = hSB[(size_t)r * KS + s];
        }
    uint8_t *A, *B, *SA, *SB;
    float *C;
    tmap_t hm[2], *dm;
    cudaMalloc((void **)&A, (size_t)M * KB), cudaMalloc((void **)&B, (size_t)NN * KB), cudaMalloc((void **)&C, (size_t)M * NN * 4);
    cudaMalloc((void **)&SA, (size_t)(M / 128) * nk * nck * 512), cudaMalloc((void **)&SB, (size_t)(NN / 128 + 1) * nk * nck * 512);
    cudaMalloc((void **)&dm, sizeof hm);
    cudaMemcpy(A, hA, (size_t)M * KB, cudaMemcpyHostToDevice), cudaMemcpy(B, hB, (size_t)NN * KB, cudaMemcpyHostToDevice);
    cudaMemcpy(SA, pSA, (size_t)(M / 128) * nk * nck * 512, cudaMemcpyHostToDevice), cudaMemcpy(SB, pSB, (size_t)(NN / 128 + 1) * nk * nck * 512, cudaMemcpyHostToDevice);
    encode_t enc = 0;
    cudaDriverEntryPointQueryResult qr;
    if (cudaGetDriverEntryPointByVersion("cuTensorMapEncodeTiled", (void **)&enc, 12000, cudaEnableDefault, &qr) || !enc) { printf("no cuTensorMapEncodeTiled\n"); return 1; }
    mk_tmap(enc, &hm[0], A, M, KB, BM);
    mk_tmap(enc, &hm[1], B, NN, KB, N);
    cudaMemcpy(dm, hm, sizeof hm, cudaMemcpyHostToDevice);
    const int nbb = N / 128 > 0 ? N / 128 : 1, stb = (BM * BKB + N * BKB + NCH * 512 * (1 + nbb) + 1023) / 1024 * 1024, smem = ST * stb + 1024;
    cudaFuncSetAttribute(k_tma, cudaFuncAttributeMaxDynamicSharedMemorySize, smem);
    dim3 grid(gx, M / BM);
    k_tma<<<grid, NT, smem>>>(dm, dm + 1, SA, SB, C, N, nk);
    cudaError_t e = cudaDeviceSynchronize();
    if (e) { printf("kernel: %s\n", cudaGetErrorString(e)); return 1; }
    cudaEvent_t t0, t1;
    cudaEventCreate(&t0), cudaEventCreate(&t1);
    cudaEventRecord(t0, 0);
    for (int i = 0; i < reps; i++) k_tma<<<grid, NT, smem>>>(dm, dm + 1, SA, SB, C, N, nk);
    cudaEventRecord(t1, 0);
    cudaEventSynchronize(t1);
    float ms = 0;
    cudaEventElapsedTime(&ms, t0, t1);
    ms /= reps;
    int sms = 0, clk = 0;
    cudaDeviceGetAttribute(&sms, cudaDevAttrMultiProcessorCount, 0), cudaDeviceGetAttribute(&clk, cudaDevAttrClockRate, 0);
    const double flop = 2.0 * M * NN * (double)K;
    const int ctas = gx * (M / BM), act = ctas < sms ? ctas : sms;
    printf("tma kind %d N %d M %d K %d ctas %d stages %d: %.4f ms, %.1f TFLOP/s, %.2f TFLOP/s per SM (%d), %.0f flop/clk/SM at %d MHz\n", KIND, N, M, K, ctas, ST, ms,
           flop / ms / 1e9, flop / ms / 1e9 / act, act, flop / (ms * 1e-3) / act / (clk * 1e3), clk / 1000);
    float *hC = (float *)malloc((size_t)M * NN * 4);
    cudaMemcpy(hC, C, (size_t)M * NN * 4, cudaMemcpyDeviceToHost);
    int bad = 0;
    double maxe = 0;
    const int step = NN > 256 ? 37 : 1;
    for (int m = 0; m < M; m += (M > 256 ? 13 : 1))
        for (int n = 0; n < NN; n += step) {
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
            if (er > maxe) maxe = er;
            if (er > 1e-3 * (1 + fabs(s)) && er > 2e-6 * sab && bad++ < 5) printf("  C[%d][%d] = %g, want %g\n", m, n, g, s);
        }
    printf("%s: max err %g, %d bad\n", bad ? "FAIL" : "ok", maxe, bad);
    return bad != 0;
}

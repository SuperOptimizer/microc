/* nvcc: -gencode arch=compute_120a,code=sm_120a */
/* The sparse matrix products (mma.sp::ordered_metadata): A 2:4 sparse along K (pair-wise 4:8 for e2m1 under kind::mxf4 /
   mxf4nvf4), stored compressed, the positions of its nonzeros in the metadata. bf16 m16n8k32; e4m3 m16n8k64 block-scaled
   (scale_vec::1X: a power a row of A / column of B for all 64 of K); e2m1 m16n8k128 block-scaled under mxf4nvf4 scale_vec::4X
   (a power every 32 of K) and mxf4 scale_vec::2X (every 64). Small values: every result is exact.
   Fragments (lane l = 4 g + t): A register r holds row g + 8 (r & 1), the nonzeros of K [K/2 (r >> 1) + K/8 t, + K/8);
   B register r the K [K/4 r + K/16 t, + K/16) of column g (bf16: pairs, k16 fragments). The metadata (a nibble a group of
   4, e2m1: of 8; the two 2-bit indices of its kept elements, e2m1: pairs, the lower one low): e4m3 / e2m1, all lanes:
   lane 4 g + t row g + 8 (t & 1), groups 8 (t >> 1) .. + 7 (found on the GPU: the ISA's text leaves it to a figure);
   bf16 lanes 4 g + t, t < 2 (selector 0): groups 4t .. + 3 of row g in nibbles 0..3, of row g + 8 in 4..7. */
#include <stdio.h>
#include <string.h>
#include <cuda_runtime.h>

enum { NB = 4 };

__device__ __forceinline__ unsigned enc8(float lo, float hi) { unsigned short r; asm("cvt.rn.satfinite.e4m3x2.f32 %0, %1, %2;" : "=h"(r) : "f"(hi), "f"(lo)); return r; }
__device__ __forceinline__ unsigned enc4(float lo, float hi) {
    unsigned short r; asm("{ .reg .b8 t; cvt.rn.satfinite.e2m1x2.f32 t, %1, %2; cvt.u16.u8 %0, t; }" : "=h"(r) : "f"(hi), "f"(lo)); return r;
}
__device__ __forceinline__ unsigned encb(float lo, float hi) { unsigned r; asm("cvt.rn.bf16x2.f32 %0, %1, %2;" : "=r"(r) : "f"(hi), "f"(lo)); return r; }

/* A [16][128] dense (only the kept values nonzero), mt [16][32] the kept positions of each group (2 bits each: a, b, a < b),
   B [128][8], sa [16][4], sb [8][4]: C [4 products][16][8] */
__global__ void k_spmma(const float *A, const unsigned char *mt, const float *B, const unsigned char *sa, const unsigned char *sb, float *C)
{
    const int l = threadIdx.x, g = l >> 2, t = l & 3;
    unsigned a[4], b[4], e, ra, rb;
    float c[4];
    A += blockIdx.x * 16 * 128, mt += blockIdx.x * 16 * 32, B += blockIdx.x * 128 * 8, sa += blockIdx.x * 64, sb += blockIdx.x * 32, C += blockIdx.x * 4 * 128;
    ra = t == 0 ? *(const unsigned *)(sa + g * 4) : t == 1 ? *(const unsigned *)(sa + (g + 8) * 4) : 0x11223344u * (unsigned)l;
    rb = t == 0 ? *(const unsigned *)(sb + g * 4) : 0x55667788u ^ (unsigned)l;
#define PUT(m) (C[(m) * 128 + g * 8 + 2 * t] = c[0], C[(m) * 128 + g * 8 + 2 * t + 1] = c[1], \
                C[(m) * 128 + (g + 8) * 8 + 2 * t] = c[2], C[(m) * 128 + (g + 8) * 8 + 2 * t + 1] = c[3])
    /* the kept values of group q (width w) of row r: element indices into v[0], v[1] */
#define KEPT(r, q, w, v0, v1) do { const int m_ = mt[(r) * 32 + (q)]; v0 = (q) * (w) + (m_ & 3) * ((w) / 4); v1 = (q) * (w) + (m_ >> 2) * ((w) / 4); } while (0)
    /* metadata of lane 4g + t: row g + 8 (t & 1), groups 8 (t >> 1) .. + 7 in nibbles 0..7 */
#define META() do { e = 0; for (int i = 0; i < 8; i++) e |= (unsigned)mt[(g + 8 * (t & 1)) * 32 + 8 * (t >> 1) + i] << (4 * i); } while (0)
    /* bf16, K 32: A register r: row g + 8 (r & 1), group (r >> 1) 4 + t (4 wide) */
    for (int r = 0; r < 4; r++) {
        int i0, i1;
        KEPT(g + 8 * (r & 1), (r >> 1) * 4 + t, 4, i0, i1);
        a[r] = encb(A[(g + 8 * (r & 1)) * 128 + i0], A[(g + 8 * (r & 1)) * 128 + i1]);
    }
    for (int r = 0; r < 4; r++) b[r] = encb(B[(8 * r + 2 * t) * 8 + g], B[(8 * r + 2 * t + 1) * 8 + g]);
    e = 0;
    if (t < 2) for (int i = 0; i < 8; i++) e |= (unsigned)mt[(g + 8 * (i >> 2)) * 32 + 4 * t + (i & 3)] << (4 * i);
    c[0] = 1, c[1] = -2, c[2] = 0.5f, c[3] = 0;
    asm volatile("mma.sp::ordered_metadata.sync.aligned.m16n8k32.row.col.f32.bf16.bf16.f32 {%0,%1,%2,%3}, {%4,%5,%6,%7}, {%8,%9,%10,%11}, {%0,%1,%2,%3}, %12, 0x0;"
                 : "+f"(c[0]), "+f"(c[1]), "+f"(c[2]), "+f"(c[3]) : "r"(a[0]), "r"(a[1]), "r"(a[2]), "r"(a[3]), "r"(b[0]), "r"(b[1]), "r"(b[2]), "r"(b[3]), "r"(e));
    PUT(0);
    /* e4m3, K 64: A register r: row g + 8 (r & 1), groups (r >> 1) 8 + 2t, + 1 */
    for (int r = 0; r < 4; r++) {
        const int row = g + 8 * (r & 1), q = (r >> 1) * 8 + 2 * t;
        int i0, i1, i2, i3;
        KEPT(row, q, 4, i0, i1);
        KEPT(row, q + 1, 4, i2, i3);
        a[r] = enc8(A[row * 128 + i0], A[row * 128 + i1]) | enc8(A[row * 128 + i2], A[row * 128 + i3]) << 16;
    }
    for (int r = 0; r < 4; r++) {
        const int k = 16 * r + 4 * t;
        b[r] = enc8(B[k * 8 + g], B[(k + 1) * 8 + g]) | enc8(B[(k + 2) * 8 + g], B[(k + 3) * 8 + g]) << 16;
    }
    META();
    c[0] = c[1] = c[2] = c[3] = 0.25f;
    asm volatile("mma.sp::ordered_metadata.sync.aligned.m16n8k64.row.col.kind::mxf8f6f4.block_scale.scale_vec::1X.f32.e4m3.e4m3.f32.ue8m0 "
                 "{%0,%1,%2,%3}, {%4,%5,%6,%7}, {%8,%9,%10,%11}, {%0,%1,%2,%3}, %12, 0x0, %13, {0, 0}, %14, {0, 0};"
                 : "+f"(c[0]), "+f"(c[1]), "+f"(c[2]), "+f"(c[3]) : "r"(a[0]), "r"(a[1]), "r"(a[2]), "r"(a[3]), "r"(b[0]), "r"(b[1]), "r"(b[2]), "r"(b[3]), "r"(e), "r"(ra), "r"(rb));
    PUT(1);
    /* e2m1, K 128 (groups of 8, pairs kept): A register r: row g + 8 (r & 1), groups (r >> 1) 8 + 2t, + 1 */
    for (int r = 0; r < 4; r++) {
        const int row = g + 8 * (r & 1), q = (r >> 1) * 8 + 2 * t;
        unsigned w = 0;
        for (int h = 0; h < 2; h++) {
            int i0, i1;
            KEPT(row, q + h, 8, i0, i1);
            w |= (enc4(A[row * 128 + i0], A[row * 128 + i0 + 1]) | enc4(A[row * 128 + i1], A[row * 128 + i1 + 1]) << 8) << (16 * h);
        }
        a[r] = w;
    }
    for (int r = 0; r < 4; r++) {
        const int k = 32 * r + 8 * t;
        unsigned w = 0;
        for (int j = 0; j < 8; j += 2) w |= enc4(B[(k + j) * 8 + g], B[(k + j + 1) * 8 + g]) << (4 * j);
        b[r] = w;
    }
    META();
    c[0] = c[1] = c[2] = c[3] = 0;
    asm volatile("mma.sp::ordered_metadata.sync.aligned.m16n8k128.row.col.kind::mxf4nvf4.block_scale.scale_vec::4X.f32.e2m1.e2m1.f32.ue8m0 "
                 "{%0,%1,%2,%3}, {%4,%5,%6,%7}, {%8,%9,%10,%11}, {%0,%1,%2,%3}, %12, 0x0, %13, {0, 0}, %14, {0, 0};"
                 : "+f"(c[0]), "+f"(c[1]), "+f"(c[2]), "+f"(c[3]) : "r"(a[0]), "r"(a[1]), "r"(a[2]), "r"(a[3]), "r"(b[0]), "r"(b[1]), "r"(b[2]), "r"(b[3]), "r"(e), "r"(ra), "r"(rb));
    PUT(2);
    c[0] = c[1] = c[2] = c[3] = -1;
    asm volatile("mma.sp::ordered_metadata.sync.aligned.m16n8k128.row.col.kind::mxf4.block_scale.scale_vec::2X.f32.e2m1.e2m1.f32.ue8m0 "
                 "{%0,%1,%2,%3}, {%4,%5,%6,%7}, {%8,%9,%10,%11}, {%0,%1,%2,%3}, %12, 0x0, %13, {0, 0}, %14, {0, 0};"
                 : "+f"(c[0]), "+f"(c[1]), "+f"(c[2]), "+f"(c[3]) : "r"(a[0]), "r"(a[1]), "r"(a[2]), "r"(a[3]), "r"(b[0]), "r"(b[1]), "r"(b[2]), "r"(b[3]), "r"(e), "r"(ra), "r"(rb));
    PUT(3);
}

static float hA[NB][16][128], hB[NB][128][8], hC[NB][4][16][8];
static unsigned char hm[NB][16][32], hsa[NB][16][4], hsb[NB][8][4];
static float pw(int e) { float f = 1; for (; e > 0; e--) f *= 2; for (; e < 0; e++) f *= 0.5f; return f; }

int main(void)
{
    static const float both[] = {0, 0.5f, 1, 1.5f, 2, 3, 4, 6};
    static const unsigned char pairs[6] = {0x4, 0x8, 0xc, 0x9, 0xd, 0xe};   /* (a, b): 01 02 03 12 13 23, the lower low */
    static const char *const name[4] = {"bf16 k32", "e4m3 k64, a power a row", "e2m1 k128, a power every 32", "e2m1 k128, a power every 64"};
    float *dA, *dB, *dC;
    unsigned char *dm, *dsa, *dsb;
    unsigned s = 4242;
    int bad = 0;
    for (int bk = 0; bk < NB; bk++) {
        for (int r = 0; r < 16; r++)
            for (int q = 0; q < 32; q++) {
                s = s * 1664525u + 1013904223u;
                /* block 0: the same pair everywhere (01) except in a few groups; the rest random */
                hm[bk][r][q] = bk == 0 && (r + q) % 5 ? 0x4 : pairs[(s >> 16) % 6];
            }
        for (int i = 0; i < 128 * 8; i++) { s = s * 1664525u + 1013904223u; hB[bk][i / 8][i % 8] = both[(s >> 16) % 8] * ((s >> 20) & 1 ? -1.0f : 1.0f); }
        for (int i = 0; i < 64; i++) { s = s * 1664525u + 1013904223u; hsa[bk][i / 4][i % 4] = (unsigned char)(127 + (int)((s >> 16) % 9) - 4); }
        for (int i = 0; i < 32; i++) { s = s * 1664525u + 1013904223u; hsb[bk][i / 4][i % 4] = (unsigned char)(127 + (int)((s >> 16) % 7) - 3); }
        for (int r = 0; r < 16; r++)
            for (int k = 0; k < 128; k++) { s = s * 1664525u + 1013904223u; hA[bk][r][k] = both[1 + (s >> 16) % 7] * ((s >> 20) & 1 ? -1.0f : 1.0f); }
    }
    cudaMalloc(&dA, sizeof hA); cudaMalloc(&dB, sizeof hB); cudaMalloc(&dC, sizeof hC); cudaMalloc(&dm, sizeof hm); cudaMalloc(&dsa, sizeof hsa); cudaMalloc(&dsb, sizeof hsb);
    cudaMemcpy(dA, hA, sizeof hA, cudaMemcpyHostToDevice); cudaMemcpy(dB, hB, sizeof hB, cudaMemcpyHostToDevice); cudaMemcpy(dm, hm, sizeof hm, cudaMemcpyHostToDevice);
    cudaMemcpy(dsa, hsa, sizeof hsa, cudaMemcpyHostToDevice); cudaMemcpy(dsb, hsb, sizeof hsb, cudaMemcpyHostToDevice);
    k_spmma<<<NB, 32>>>(dA, dm, dB, dsa, dsb, dC);
    if (cudaDeviceSynchronize() != cudaSuccess) { printf("failed: %s\n", cudaGetErrorString(cudaGetLastError())); return 1; }
    cudaMemcpy(hC, dC, sizeof hC, cudaMemcpyDeviceToHost);
    for (int m = 0; m < 4; m++) {
        int wrong = 0;
        double sum = 0;
        const int K = m == 0 ? 32 : m == 1 ? 64 : 128, w = m >= 2 ? 8 : 4, per = m == 0 ? 32 : m == 1 ? 64 : m == 2 ? 32 : 64;
        for (int bk = 0; bk < NB; bk++)
            for (int r = 0; r < 16; r++)
                for (int n = 0; n < 8; n++) {
                    static const float init[4] = {1, -2, 0.5f, 0};
                    float want = m == 0 ? init[(r >= 8) * 2 + (n & 1)] : m == 1 ? 0.25f : m == 2 ? 0 : -1, got = hC[bk][m][r][n];
                    for (int q0 = 0; q0 < K / per; q0++) {
                        float part = 0;
                        for (int k = q0 * per; k < (q0 + 1) * per; k++) {
                            const int q = k / w, mm = hm[bk][r][q], j = (k % w) / (w / 4);   /* (e2m1: the pair) */
                            if (j == (mm & 3) || j == (mm >> 2)) part += hA[bk][r][k] * hB[bk][k][n];
                        }
                        want += m == 0 ? part : part * pw(hsa[bk][r][q0] - 127 + hsb[bk][n][q0] - 127);
                    }
                    if (got != want) {
                        if (wrong < 3) printf("%s: block %d row %d column %d: %g, not %g\n", name[m], bk, r, n, got, want);
                        wrong++;
                    }
                    sum += (double)got * (r * 8 + n + 1);
                }
        printf("%-28s wrong %d sum %.4f\n", name[m], wrong, sum);
        bad |= wrong != 0;
    }
    return bad;
}

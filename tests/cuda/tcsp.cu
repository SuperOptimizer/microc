/* Sparse tensor cores: mma.sp::ordered_metadata m16n8k32 (A 2:4 along K, compressed to 16 x 16, sparsity selector 0),
   bf16 and f16, as nwc's sparse convolutions use it. Lane 4g + t's A register q holds row g + 8 (q & 1), the 4-wide
   group t + 4 (q >> 1) of K: its two values, the lower index low; lanes 4g, 4g + 1 hold the metadata, nibble n of lane
   4g + s row g's group 4s + n, nibble 4 + n row g + 8's. Small integers, so every sum is exact; checked on the host. */
#include <stdio.h>
#include <string.h>
#include <cuda_runtime.h>
enum { NB = 6 };
__device__ __forceinline__ void spb(float *d, const unsigned *a, const unsigned *b, unsigned e) {
    asm volatile("mma.sp::ordered_metadata.sync.aligned.m16n8k32.row.col.f32.bf16.bf16.f32 {%0,%1,%2,%3}, {%4,%5,%6,%7}, {%8,%9,%10,%11}, {%0,%1,%2,%3}, %12, 0x0;\n"
                 : "+f"(d[0]), "+f"(d[1]), "+f"(d[2]), "+f"(d[3]) : "r"(a[0]), "r"(a[1]), "r"(a[2]), "r"(a[3]), "r"(b[0]), "r"(b[1]), "r"(b[2]), "r"(b[3]), "r"(e));
}
__device__ __forceinline__ void sph(float *d, const unsigned *a, const unsigned *b, unsigned e) {
    asm volatile("mma.sp::ordered_metadata.sync.aligned.m16n8k32.row.col.f32.f16.f16.f32 {%0,%1,%2,%3}, {%4,%5,%6,%7}, {%8,%9,%10,%11}, {%0,%1,%2,%3}, %12, 0x0;\n"
                 : "+f"(d[0]), "+f"(d[1]), "+f"(d[2]), "+f"(d[3]) : "r"(a[0]), "r"(a[1]), "r"(a[2]), "r"(a[3]), "r"(b[0]), "r"(b[1]), "r"(b[2]), "r"(b[3]), "r"(e));
}
/* in: per block, per lane: 4 A words, 4 B words, the metadata word (bf16 then f16 sets) */
__global__ void k(const unsigned *in, float *out)
{
    int l = threadIdx.x, g = l >> 2, t = l & 3;
    const unsigned *p = in + (blockIdx.x * 2) * 32 * 9 + l * 9;
    float d[4] = {1, 2, 3, 4};
    spb(d, p, p + 4, p[8]);
    float *o = out + blockIdx.x * 2 * 128;
    o[g * 8 + 2 * t] = d[0]; o[g * 8 + 2 * t + 1] = d[1]; o[(g + 8) * 8 + 2 * t] = d[2]; o[(g + 8) * 8 + 2 * t + 1] = d[3];
    p += 32 * 9; o += 128;
    float h[4] = {1, 2, 3, 4};
    sph(h, p, p + 4, p[8]);
    o[g * 8 + 2 * t] = h[0]; o[g * 8 + 2 * t + 1] = h[1]; o[(g + 8) * 8 + 2 * t] = h[2]; o[(g + 8) * 8 + 2 * t + 1] = h[3];
}
static int hA[NB][2][16][32], hB[NB][2][32][8];
static unsigned hin[NB][2][32][9];
static float hout[NB][2][16][8];
static unsigned bits(int v, int half) {   /* a small integer as bf16 or f16 */
    if (!half) { float f = (float)v; unsigned u; memcpy(&u, &f, 4); return u >> 16; }
    if (!v) return 0;
    unsigned s = v < 0 ? 0x8000 : 0, a = v < 0 ? -v : v, e = 0;
    while ((a >> e) > 1) e++;
    return s | (e + 15) << 10 | ((a << (10 - e)) & 0x3ff);
}
int main(void)
{
    unsigned x = 777;
#define R() (x = x * 1103515245u + 12345u, (x >> 16))
    for (int b = 0; b < NB; b++)
        for (int s = 0; s < 2; s++) {
            int ix[16][8][2];
            for (int r = 0; r < 16; r++)
                for (int G = 0; G < 8; G++) {
                    int i0 = R() % 3, i1 = i0 + 1 + R() % (3 - i0);
                    for (int j = 0; j < 4; j++) hA[b][s][r][4 * G + j] = 0;
                    hA[b][s][r][4 * G + i0] = (int)(R() % 9) - 4;
                    hA[b][s][r][4 * G + i1] = (int)(R() % 9) - 4;
                    ix[r][G][0] = i0, ix[r][G][1] = i1;
                }
            for (int k = 0; k < 32; k++)
                for (int n = 0; n < 8; n++) hB[b][s][k][n] = (int)(R() % 9) - 4;
            for (int l = 0; l < 32; l++) {
                int g = l >> 2, t = l & 3;
                unsigned *w = hin[b][s][l];
                for (int q = 0; q < 4; q++) {
                    int r = g + 8 * (q & 1), G = t + 4 * (q >> 1);
                    w[q] = bits(hA[b][s][r][4 * G + ix[r][G][0]], s) | bits(hA[b][s][r][4 * G + ix[r][G][1]], s) << 16;
                }
                for (int j = 0; j < 4; j++) w[4 + j] = bits(hB[b][s][8 * j + 2 * t][g], s) | bits(hB[b][s][8 * j + 2 * t + 1][g], s) << 16;
                w[8] = 0;
                if (t < 2)
                    for (int n = 0; n < 8; n++) {
                        int r = g + 8 * (n >> 2), G = 4 * t + (n & 3);
                        w[8] |= (unsigned)(ix[r][G][0] | ix[r][G][1] << 2) << (4 * n);
                    }
            }
        }
    unsigned *din; float *dout;
    cudaMalloc(&din, sizeof hin); cudaMalloc(&dout, sizeof hout);
    cudaMemcpy(din, hin, sizeof hin, cudaMemcpyHostToDevice);
    k<<<NB, 32>>>(din, dout);
    if (cudaDeviceSynchronize() != cudaSuccess) { printf("failed: %s\n", cudaGetErrorString(cudaGetLastError())); return 1; }
    cudaMemcpy(hout, dout, sizeof hout, cudaMemcpyDeviceToHost);
    int bad[2] = {0, 0};
    for (int b = 0; b < NB; b++)
        for (int s = 0; s < 2; s++)
            for (int r = 0; r < 16; r++)
                for (int n = 0; n < 8; n++) {
                    int d = 0;
                    for (int k = 0; k < 32; k++) d += hA[b][s][r][k] * hB[b][s][k][n];
                    float want = d + (float)(1 + (r >= 8) * 2 + (n & 1));
                    if (hout[b][s][r][n] != want) { if (!bad[s]) printf("%s: block %d row %d col %d: %g not %g\n", s ? "f16" : "bf16", b, r, n, hout[b][s][r][n], want); bad[s]++; }
                }
    printf("sparse bf16 wrong %d, f16 wrong %d\n", bad[0], bad[1]);
    return bad[0] || bad[1];
}

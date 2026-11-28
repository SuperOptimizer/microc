/* nvcuda::wmma (cuda/devinc/mma.h): 16x16x16 tiles of halves into float sums, through the tensor cores on a GPU
   (two mma.sync.m16n8k16 a tile) and through the run time's mma on the CPU. A and B row- and column-major, with
   strides that are not the tile's side, sums carried over two multiplications, the accumulator loaded and stored
   both ways; then a float tile, which is plain arithmetic. The matrices hold small whole numbers, so every sum is
   exact whatever order it is added in, and is held against the host's. */
#include <stdio.h>
#include <string.h>
#include <cuda_runtime.h>
#include <cuda_fp16.h>
#include <mma.h>
using namespace nvcuda;

#define LD 20 /* the stride of the matrices in memory */

__global__ void k_wmma(const __half *a, const __half *bc, const __half *br, const float *c0, float *o1, float *o2, float *o3)
{
    wmma::fragment<wmma::matrix_a, 16, 16, 16, __half, wmma::row_major> fa;
    wmma::fragment<wmma::matrix_a, 16, 16, 16, __half, wmma::col_major> fac;
    wmma::fragment<wmma::matrix_b, 16, 16, 16, __half, wmma::col_major> fbc;
    wmma::fragment<wmma::matrix_b, 16, 16, 16, __half, wmma::row_major> fbr;
    wmma::fragment<wmma::accumulator, 16, 16, 16, float> acc, acc2;
    wmma::fill_fragment(acc, 0.f);
    wmma::load_matrix_sync(fa, a, LD);
    wmma::load_matrix_sync(fbc, bc, LD);
    wmma::load_matrix_sync(fbr, br, LD);
    wmma::mma_sync(acc, fa, fbc, acc);            /* A B */
    wmma::store_matrix_sync(o1, acc, LD, wmma::mem_row_major);
    wmma::mma_sync(acc, fa, fbr, acc);            /* + A B' */
    wmma::store_matrix_sync(o2, acc, LD, wmma::mem_col_major);
    wmma::load_matrix_sync(acc2, c0, LD, wmma::mem_col_major);
    wmma::load_matrix_sync(fac, a, LD);           /* a read by columns: A transposed */
    wmma::mma_sync(acc2, fac, fbr, acc2);         /* C + At B' */
    for (int e = 0; e < 8; e++) acc2.x[e] *= 2.f; /* (the elements are the thread's own, wherever they lie) */
    wmma::store_matrix_sync(o3, acc2, LD, wmma::mem_row_major);
}
__global__ void k_wmma_f(const float *a, const float *b, float *o)
{
    wmma::fragment<wmma::matrix_a, 16, 16, 16, float, wmma::row_major> fa;
    wmma::fragment<wmma::matrix_b, 16, 16, 16, float, wmma::col_major> fb;
    wmma::fragment<wmma::accumulator, 16, 16, 16, float> acc;
    wmma::fill_fragment(acc, 1.f);
    wmma::load_matrix_sync(fa, a, LD);
    wmma::load_matrix_sync(fb, b, LD);
    wmma::mma_sync(acc, fa, fb, acc);
    wmma::store_matrix_sync(o, acc, LD, wmma::mem_row_major);
}

static float ha[16 * LD], hbc[16 * LD], hbr[16 * LD], hc[16 * LD], h1[16 * LD], h2[16 * LD], h3[16 * LD], hf[16 * LD];
static __half qa[16 * LD], qbc[16 * LD], qbr[16 * LD];

int main(void)
{
    __half *da, *dbc, *dbr;
    float *dc, *d1, *d2, *d3, *dfa, *dfb, *df;
    unsigned s = 12345u, sum[4] = {0, 0, 0, 0};
    int i, j, k, bad = 0;
    for (i = 0; i < 16 * LD; i++) {
        s = s * 1664525u + 1013904223u; ha[i] = (float)((int)(s >> 24) % 9 - 4);
        s = s * 1664525u + 1013904223u; hbc[i] = (float)((int)(s >> 24) % 7 - 3);
        s = s * 1664525u + 1013904223u; hbr[i] = (float)((int)(s >> 24) % 5 - 2);
        s = s * 1664525u + 1013904223u; hc[i] = (float)((int)(s >> 24) % 100);
        qa[i] = __float2half(ha[i]); qbc[i] = __float2half(hbc[i]); qbr[i] = __float2half(hbr[i]);
    }
    cudaMalloc(&da, sizeof qa); cudaMalloc(&dbc, sizeof qbc); cudaMalloc(&dbr, sizeof qbr); cudaMalloc(&dc, sizeof hc);
    cudaMalloc(&d1, sizeof h1); cudaMalloc(&d2, sizeof h2); cudaMalloc(&d3, sizeof h3);
    cudaMalloc(&dfa, sizeof ha); cudaMalloc(&dfb, sizeof hbc); cudaMalloc(&df, sizeof hf);
    cudaMemcpy(da, qa, sizeof qa, cudaMemcpyHostToDevice); cudaMemcpy(dbc, qbc, sizeof qbc, cudaMemcpyHostToDevice);
    cudaMemcpy(dbr, qbr, sizeof qbr, cudaMemcpyHostToDevice); cudaMemcpy(dc, hc, sizeof hc, cudaMemcpyHostToDevice);
    cudaMemcpy(dfa, ha, sizeof ha, cudaMemcpyHostToDevice); cudaMemcpy(dfb, hbc, sizeof hbc, cudaMemcpyHostToDevice);
    cudaMemset(d1, 0, sizeof h1); cudaMemset(d2, 0, sizeof h2); cudaMemset(d3, 0, sizeof h3); cudaMemset(df, 0, sizeof hf);
    k_wmma<<<1, 32>>>(da, dbc, dbr, dc, d1, d2, d3);
    k_wmma_f<<<1, 32>>>(dfa, dfb, df);
    cudaMemcpy(h1, d1, sizeof h1, cudaMemcpyDeviceToHost); cudaMemcpy(h2, d2, sizeof h2, cudaMemcpyDeviceToHost);
    cudaMemcpy(h3, d3, sizeof h3, cudaMemcpyDeviceToHost); cudaMemcpy(hf, df, sizeof hf, cudaMemcpyDeviceToHost);
    for (i = 0; i < 16; i++)
        for (j = 0; j < 16; j++) {
            float p1 = 0, p2 = 0, p3 = 0;
            for (k = 0; k < 16; k++) {
                p1 += ha[i * LD + k] * hbc[j * LD + k];   /* B by columns: (k, j) at [j][k] */
                p2 += ha[i * LD + k] * hbr[k * LD + j];
                p3 += ha[k * LD + i] * hbr[k * LD + j];
            }
            if (h1[i * LD + j] != p1) bad++;
            if (h2[j * LD + i] != p1 + p2) bad++;
            if (h3[i * LD + j] != 2.f * (hc[j * LD + i] + p3)) bad++;
            if (hf[i * LD + j] != 1.f + p1) bad++;
            sum[0] = sum[0] * 31u + (unsigned)(int)h1[i * LD + j]; sum[1] = sum[1] * 31u + (unsigned)(int)h2[j * LD + i];
            sum[2] = sum[2] * 31u + (unsigned)(int)h3[i * LD + j]; sum[3] = sum[3] * 31u + (unsigned)(int)hf[i * LD + j];
        }
    printf("A B %08x  + A B' %08x  2 (C + At B') %08x  float %08x\n", sum[0], sum[1], sum[2], sum[3]);
    printf(bad ? "WRONG %d\n" : "all as the host has them\n", bad);
    return 0;
}

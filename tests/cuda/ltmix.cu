/* cublasLtMatmul against sums in doubles on the host: floats and halves in every mix that the GPU of a Mac is given
   (cuda/metal.c: MPS between kernels of ours) and that Accelerate and the run time's own loop compute elsewhere;
   transposes, batches (strided and tight), beta with C that is D and that is not, bias and ReLU. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <cuda_runtime.h>
#include <cublasLt.h>
static unsigned rs = 1;
static float rnd(void) { rs = rs * 1664525u + 1013904223u; return (float)((int)(rs >> 8) % 2001 - 1000) / 1000.0f; }
/* one case: types (0 float, 1 half) of A/B, of D (and C), of the bias (-1: none); returns the worst error against doubles on the host */
static double run(const char *name, int m, int n, int k, int nb, int ta, int tb, int tab, int td, int tbias, int relu, float beta, int cisd, int reps)
{
    cublasLtHandle_t h; cublasLtMatmulDesc_t d; cublasLtMatrixLayout_t la, lb, lc, ld;
    int ar = ta ? k : m, ac = ta ? m : k, br = tb ? n : k, bc = tb ? k : n, lda = ar + (reps < 0 ? 0 : 3), ldb = br + (reps < 0 ? 0 : 1), ldd = m + (reps < 0 ? 0 : 2), i, j, l, b, op, r;
    size_t sa = (size_t)lda * ac + (reps < 0 ? 0 : 5), sb = (size_t)ldb * bc + (reps < 0 ? 0 : 7), sd = (size_t)ldd * n + (reps < 0 ? 0 : 3), ea = tab ? 2 : 4, ed = td ? 2 : 4, eb = tbias == 1 ? 2 : 4, q;
    float *ha = (float *)malloc(sa * nb * 4), *hb = (float *)malloc(sb * nb * 4), *hc = (float *)malloc(sd * nb * 4), *hd = (float *)malloc(sd * nb * 4), *hbias = (float *)malloc(m * 4), alpha = 0.75f;
    void *A, *B, *C, *D, *bias, *tmp = malloc((sa > sd ? sa : sd) * nb * 4 + sb * nb * 4);
    double worst = 0, scale = 0;
    cudaMalloc(&A, sa * nb * ea); cudaMalloc(&B, sb * nb * ea); cudaMalloc(&C, sd * nb * ed); cudaMalloc(&D, sd * nb * ed); cudaMalloc(&bias, m * 4);
#define UP(dst, src, cnt, half) do { if (half) { for (q = 0; q < (cnt); q++) { ((_Float16 *)tmp)[q] = (_Float16)(src)[q]; (src)[q] = (float)((_Float16 *)tmp)[q]; } cudaMemcpy(dst, tmp, (cnt) * 2, cudaMemcpyHostToDevice); } else cudaMemcpy(dst, src, (cnt) * 4, cudaMemcpyHostToDevice); } while (0)
    for (q = 0; q < sa * nb; q++) ha[q] = rnd(); for (q = 0; q < sb * nb; q++) hb[q] = rnd(); for (q = 0; q < sd * nb; q++) hc[q] = rnd() * 4; for (i = 0; i < m; i++) hbias[i] = rnd() * 2;
    UP(A, ha, sa * nb, tab); UP(B, hb, sb * nb, tab); UP(C, hc, sd * nb, td); UP(cisd ? D : C, hc, sd * nb, td); UP(bias, hbias, (size_t)m, tbias == 1);
    (void)eb;
    cublasLtCreate(&h); cublasLtMatmulDescCreate(&d, CUBLAS_COMPUTE_32F, CUDA_R_32F);
    op = ta ? CUBLAS_OP_T : CUBLAS_OP_N; cublasLtMatmulDescSetAttribute(d, CUBLASLT_MATMUL_DESC_TRANSA, &op, sizeof op);
    op = tb ? CUBLAS_OP_T : CUBLAS_OP_N; cublasLtMatmulDescSetAttribute(d, CUBLASLT_MATMUL_DESC_TRANSB, &op, sizeof op);
    if (tbias >= 0 || relu) {
        cublasLtEpilogue_t e = tbias >= 0 ? (relu ? CUBLASLT_EPILOGUE_RELU_BIAS : CUBLASLT_EPILOGUE_BIAS) : CUBLASLT_EPILOGUE_RELU;
        cublasLtMatmulDescSetAttribute(d, CUBLASLT_MATMUL_DESC_EPILOGUE, &e, sizeof e);
        if (tbias >= 0) { cudaDataType_t bt = tbias ? CUDA_R_16F : CUDA_R_32F; cublasLtMatmulDescSetAttribute(d, CUBLASLT_MATMUL_DESC_BIAS_DATA_TYPE, &bt, sizeof bt); cublasLtMatmulDescSetAttribute(d, CUBLASLT_MATMUL_DESC_BIAS_POINTER, &bias, sizeof bias); }
    }
    cublasLtMatrixLayoutCreate(&la, tab ? CUDA_R_16F : CUDA_R_32F, ar, ac, lda); cublasLtMatrixLayoutCreate(&lb, tab ? CUDA_R_16F : CUDA_R_32F, br, bc, ldb);
    cublasLtMatrixLayoutCreate(&lc, td ? CUDA_R_16F : CUDA_R_32F, m, n, ldd); cublasLtMatrixLayoutCreate(&ld, td ? CUDA_R_16F : CUDA_R_32F, m, n, ldd);
    if (nb > 1) { long long s; cublasLtMatrixLayout_t L[4] = {la, lb, lc, ld}; long long st[4] = {(long long)sa, (long long)sb, (long long)sd, (long long)sd};
        for (i = 0; i < 4; i++) { cublasLtMatrixLayoutSetAttribute(L[i], CUBLASLT_MATRIX_LAYOUT_BATCH_COUNT, &nb, sizeof nb); s = st[i]; cublasLtMatrixLayoutSetAttribute(L[i], CUBLASLT_MATRIX_LAYOUT_STRIDED_BATCH_OFFSET, &s, sizeof s); } }
    r = (int)cublasLtMatmul(h, d, &alpha, A, la, B, lb, &beta, cisd ? D : C, lc, D, ld, 0, 0, 0, 0);
    cudaDeviceSynchronize();
    if (td) { cudaMemcpy(tmp, D, sd * nb * 2, cudaMemcpyDeviceToHost); for (q = 0; q < sd * nb; q++) hd[q] = (float)((_Float16 *)tmp)[q]; } else cudaMemcpy(hd, D, sd * nb * 4, cudaMemcpyDeviceToHost);
    for (b = 0; b < nb; b += nb > 3 ? nb - 1 : 1) for (j = 0; j < n; j += 1 + n / 37) for (i = 0; i < m; i += 1 + m / 41) {
        double s = 0, v;
        for (l = 0; l < k; l++) s += (double)ha[b * sa + (ta ? (size_t)i * lda + l : (size_t)l * lda + i)] * hb[b * sb + (tb ? (size_t)l * ldb + j : (size_t)j * ldb + l)];
        v = alpha * s + (beta != 0 ? beta * hc[b * sd + (size_t)j * ldd + i] : 0) + (tbias >= 0 ? hbias[i] : 0);
        if (relu && v < 0) v = 0;
        if (fabs(v - hd[b * sd + (size_t)j * ldd + i]) > worst) worst = fabs(v - hd[b * sd + (size_t)j * ldd + i]);
        if (fabs(v) > scale) scale = fabs(v);
    }
    /* a float sum of k products, or that rounded to a half */
    printf("%-34s %s\n", name, r == 0 && worst <= (td ? scale * 1.3e-3 : scale * 1e-5) ? "ok" : "WRONG");
    cudaFree(A); cudaFree(B); cudaFree(C); cudaFree(D); cudaFree(bias); free(ha); free(hb); free(hc); free(hd); free(hbias); free(tmp);
    return worst;
}
int main(void)
{
    /* (the larger ones: of the size the GPU of a Mac is given; the small ones stay on the CPU there)
        name                               m    n    k   nb ta tb AB  D bias relu beta C=D layout */
    run("small f32",                       37,  53,  29, 1, 0, 0, 0, 0, -1, 0, 0,    1, 0);
    run("small f16 T/N bias16 relu",       37,  53,  29, 3, 1, 0, 1, 1,  1, 1, 0,    1, 0);
    run("f32 N/N",                         160, 192, 144, 1, 0, 0, 0, 0, -1, 0, 0,    1, 0);
    run("f32 T/T beta C==D",               160, 192, 144, 1, 1, 1, 0, 0, -1, 0, 2.f,  1, 0);
    run("f32 N/T beta C!=D",               160, 192, 144, 1, 0, 1, 0, 0, -1, 0, 1.5f, 0, 0);
    run("f16 T/N bias16 relu batch",       160, 192, 144, 3, 1, 0, 1, 1,  1, 1, 0,    1, 0);
    run("f16->f32 N/T batch",              160, 192, 144, 3, 0, 1, 1, 0, -1, 0, 0,    1, 0);
    run("f32->f16 T/T bias32 beta C==D",   160, 192, 144, 2, 1, 1, 0, 1,  0, 0, .5f,  1, 0);
    run("f16 T/N beta C==D",               160, 192, 144, 1, 1, 0, 1, 1, -1, 0, .5f,  1, 0);
    run("f16 batch tight N/T beta C==D",   160, 192, 144, 3, 0, 1, 1, 1, -1, 0, .5f,  1, -1);
    run("f16->f32 N/N",                    160, 192, 144, 1, 0, 0, 1, 0, -1, 0, 0,    1, 0);
    run("f32 batch strided N/N",           160, 192, 144, 3, 0, 0, 0, 0, -1, 0, 0,    1, 0);
    run("f32 batch tight T/T beta",        160, 192, 144, 3, 1, 1, 0, 0, -1, 0, 2.f,  1, -1);
    run("f16 batch relu only tight",       160, 192, 144, 3, 0, 0, 1, 1, -1, 1, 0,    1, -1);
    return 0;
}

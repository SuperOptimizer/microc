/* One ViT block forward in halves, the way ufsm's nets are built: kernels of ours (layernorm, softmax, GELU, the heads
   split and merged, the residuals) around cublasLt products. What it measures is the run time under it; on a Mac,
   cuda/metal.c:
       mcc --hosted -isystem DIR/cuda/include -IDIR/host/cuda/include -include DIR/cuda/include/mcuda_device.h \
           vitblock.cu DIR/host/cuda/lib/libmcuda.a -o vitblock
       ./vitblock [tokens [width [heads [repetitions]]]]      (1024 768 12 10)
       PROF=1 ./vitblock ...                                  the time of each stage, with a synchronization after each
   MCUDA_BACKEND=cpu MCUDA_BLAS=exact runs it on the CPU engine; the checksums must agree. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <cuda_runtime.h>
#include <cuda_fp16.h>
#include <cublasLt.h>
typedef __half H;
/* x: N tokens by C, column-major C x N (a token a column). */
__global__ void k_layernorm(const H *x, H *y, const H *g, const H *b, int C)
{   /* a block a token: the threads share the sums */
    __shared__ float s1[256], s2[256];
    int n = blockIdx.x, t = threadIdx.x, T = blockDim.x;
    float a = 0, q = 0;
    for (int c = t; c < C; c += T) { float v = __half2float(x[(size_t)n * C + c]); a += v; q += v * v; }
    s1[t] = a; s2[t] = q;
    __syncthreads();
    for (int s = T / 2; s > 0; s >>= 1) { if (t < s) { s1[t] += s1[t + s]; s2[t] += s2[t + s]; } __syncthreads(); }
    float mean = s1[0] / C, var = s2[0] / C - mean * mean, r = rsqrtf(var + 1e-6f);
    for (int c = t; c < C; c += T)
        y[(size_t)n * C + c] = __float2half((__half2float(x[(size_t)n * C + c]) - mean) * r * __half2float(g[c]) + __half2float(b[c]));
}
/* S (heads x N x N, column-major N x N a head: column q holds the scores of query q against every key): softmax down each column */
__global__ void k_softmax(const float *s, H *p, int N, float scale)
{
    __shared__ float m[256], z[256];
    int q = blockIdx.x, h = blockIdx.y, t = threadIdx.x, T = blockDim.x;
    const float *sh = s + (size_t)h * N * N;
    H *ph = p + (size_t)h * N * N;
    float mx = -1e30f, sum = 0;
    for (int j = t; j < N; j += T) mx = fmaxf(mx, sh[(size_t)q * N + j] * scale);
    m[t] = mx;
    __syncthreads();
    for (int k = T / 2; k > 0; k >>= 1) { if (t < k) m[t] = fmaxf(m[t], m[t + k]); __syncthreads(); }
    mx = m[0];
    for (int j = t; j < N; j += T) sum += expf(sh[(size_t)q * N + j] * scale - mx);
    z[t] = sum;
    __syncthreads();
    for (int k = T / 2; k > 0; k >>= 1) { if (t < k) z[t] += z[t + k]; __syncthreads(); }
    float inv = 1.f / z[0];
    for (int j = t; j < N; j += T) ph[(size_t)q * N + j] = __float2half(expf(sh[(size_t)q * N + j] * scale - mx) * inv);
}
__global__ void k_gelu(H *x, size_t n)
{
    size_t i = (size_t)blockIdx.x * blockDim.x + threadIdx.x;
    if (i < n) { float v = __half2float(x[i]); x[i] = __float2half(0.5f * v * (1.f + erff(v * 0.70710678f))); }
}
__global__ void k_add(H *y, const H *x, size_t n)
{
    size_t i = (size_t)blockIdx.x * blockDim.x + threadIdx.x;
    if (i < n) y[i] = __float2half(__half2float(y[i]) + __half2float(x[i]));
}
/* qkv (3C x N) to heads: q, k, v each heads x (D x N) */
__global__ void k_split(const H *qkv, H *q, H *k, H *v, int N, int C, int heads)
{
    int n = blockIdx.x, c = threadIdx.x + blockIdx.y * blockDim.x, D = C / heads;
    if (c >= C) return;
    int h = c / D, d = c % D;
    size_t o = ((size_t)h * N + n) * D + d;
    q[o] = qkv[(size_t)n * 3 * C + c]; k[o] = qkv[(size_t)n * 3 * C + C + c]; v[o] = qkv[(size_t)n * 3 * C + 2 * C + c];
}
__global__ void k_merge(const H *o, H *y, int N, int C, int heads)
{
    int n = blockIdx.x, c = threadIdx.x + blockIdx.y * blockDim.x, D = C / heads;
    if (c >= C) return;
    y[(size_t)n * C + c] = o[((size_t)(c / D) * N + n) * D + c % D];
}
static double now(void) { struct timeval t; gettimeofday(&t, 0); return t.tv_sec * 1e3 + t.tv_usec * 1e-3; }
static cublasLtHandle_t lt;
typedef struct { cublasLtMatmulDesc_t d; cublasLtMatrixLayout_t a, b, c; } Plan;
static Plan plan(int m, int n, int k, int ta, int tb, int batch, int d32, const H *bias)
{
    Plan p; int op;
    cublasLtMatmulDescCreate(&p.d, CUBLAS_COMPUTE_32F, CUDA_R_32F);
    op = ta ? CUBLAS_OP_T : CUBLAS_OP_N; cublasLtMatmulDescSetAttribute(p.d, CUBLASLT_MATMUL_DESC_TRANSA, &op, sizeof op);
    op = tb ? CUBLAS_OP_T : CUBLAS_OP_N; cublasLtMatmulDescSetAttribute(p.d, CUBLASLT_MATMUL_DESC_TRANSB, &op, sizeof op);
    if (bias) { cublasLtEpilogue_t e = CUBLASLT_EPILOGUE_BIAS; cublasLtMatmulDescSetAttribute(p.d, CUBLASLT_MATMUL_DESC_EPILOGUE, &e, sizeof e); cublasLtMatmulDescSetAttribute(p.d, CUBLASLT_MATMUL_DESC_BIAS_POINTER, &bias, sizeof bias); }
    cublasLtMatrixLayoutCreate(&p.a, CUDA_R_16F, ta ? k : m, ta ? m : k, ta ? k : m);
    cublasLtMatrixLayoutCreate(&p.b, CUDA_R_16F, tb ? n : k, tb ? k : n, tb ? n : k);
    cublasLtMatrixLayoutCreate(&p.c, d32 ? CUDA_R_32F : CUDA_R_16F, m, n, m);
    if (batch > 1) { cublasLtMatrixLayout_t L[3] = {p.a, p.b, p.c}; long long st[3] = {(long long)(ta ? k : m) * (ta ? m : k), (long long)(tb ? n : k) * (tb ? k : n), (long long)m * n};
        for (int i = 0; i < 3; i++) { cublasLtMatrixLayoutSetAttribute(L[i], CUBLASLT_MATRIX_LAYOUT_BATCH_COUNT, &batch, sizeof batch); cublasLtMatrixLayoutSetAttribute(L[i], CUBLASLT_MATRIX_LAYOUT_STRIDED_BATCH_OFFSET, &st[i], sizeof st[i]); } }
    return p;
}
static void mul(Plan p, const void *A, const void *B, void *D)
{
    float one = 1, zero = 0;
    if (cublasLtMatmul(lt, p.d, &one, A, p.a, B, p.b, &zero, D, p.c, D, p.c, 0, 0, 0, 0)) { printf("matmul failed\n"); exit(1); }
}
int main(int argc, char **argv)
{
    int N = argc > 1 ? atoi(argv[1]) : 1024, C = argc > 2 ? atoi(argv[2]) : 768, heads = argc > 3 ? atoi(argv[3]) : 12, reps = argc > 4 ? atoi(argv[4]) : 10, D = C / heads;
    int prof = getenv("PROF") != 0;
    H *x, *y, *t1, *qkv, *q, *k, *v, *p, *o, *hid, *w_qkv, *b_qkv, *w_proj, *b_proj, *w1, *b1, *w2, *b2, *g, *b;
    float *s;
    size_t NC = (size_t)N * C;
#define DM(ptr, n) cudaMalloc((void **)&ptr, (n) * sizeof *ptr)
    DM(x, NC); DM(y, NC); DM(t1, NC); DM(qkv, 3 * NC); DM(q, NC); DM(k, NC); DM(v, NC); DM(s, (size_t)heads * N * N); DM(p, (size_t)heads * N * N); DM(o, NC); DM(hid, 4 * NC);
    DM(w_qkv, (size_t)3 * C * C); DM(b_qkv, 3 * C); DM(w_proj, (size_t)C * C); DM(b_proj, C); DM(w1, (size_t)4 * C * C); DM(b1, 4 * C); DM(w2, (size_t)4 * C * C); DM(b2, C); DM(g, C); DM(b, C);
    { size_t big = (size_t)4 * C * C > 3 * NC ? (size_t)4 * C * C : 3 * NC, i; H *h = (H *)malloc(big * sizeof *h); unsigned r = 1;
#define FILL(ptr, n, sc) do { for (i = 0; i < (size_t)(n); i++) { r = r * 1664525u + 1013904223u; h[i] = __float2half((float)((int)(r >> 8) % 2001 - 1000) * (sc) / 1000.f); } cudaMemcpy(ptr, h, (n) * sizeof *h, cudaMemcpyHostToDevice); } while (0)
      FILL(x, NC, 1.f); FILL(w_qkv, (size_t)3 * C * C, .05f); FILL(b_qkv, 3 * C, .1f); FILL(w_proj, (size_t)C * C, .05f); FILL(b_proj, C, .1f);
      FILL(w1, (size_t)4 * C * C, .05f); FILL(b1, 4 * C, .1f); FILL(w2, (size_t)4 * C * C, .05f); FILL(b2, C, .1f); FILL(g, C, 1.f); FILL(b, C, .1f); free(h); }
    cublasLtCreate(&lt);
    Plan pqkv = plan(3 * C, N, C, 0, 0, 1, 0, b_qkv), pqk = plan(N, N, D, 1, 0, heads, 1, 0), ppv = plan(D, N, N, 0, 0, heads, 0, 0), pproj = plan(C, N, C, 0, 0, 1, 0, b_proj),
         p1 = plan(4 * C, N, C, 0, 0, 1, 0, b1), p2 = plan(C, N, 4 * C, 0, 0, 1, 0, b2);
    double tm[16] = {0}, t0, total = 0; const char *nm[16] = {"layernorm 1", "qkv linear", "split heads", "QK'", "softmax", "PV", "merge heads", "proj linear", "residual", "layernorm 2", "mlp linear 1", "gelu", "mlp linear 2", "residual"};
    int T = C < 256 ? 64 : 256;
#define STEP(i, ...) do { double a_ = prof ? now() : 0; __VA_ARGS__; if (prof) { cudaDeviceSynchronize(); if (r) tm[i] += now() - a_; } } while (0)
    for (int r = 0; r <= reps; r++) {
        if (r == 1) { cudaDeviceSynchronize(); t0 = now(); }
        cudaMemcpy(y, x, NC * sizeof(H), cudaMemcpyDeviceToDevice);
        STEP(0, k_layernorm<<<N, T>>>(y, t1, g, b, C));
        STEP(1, mul(pqkv, w_qkv, t1, qkv));
        STEP(2, k_split<<<dim3(N, (C + 255) / 256), 256>>>(qkv, q, k, v, N, C, heads));
        STEP(3, mul(pqk, k, q, s));          /* S(j, i) = k_j . q_i: K' Q */
        STEP(4, k_softmax<<<dim3(N, heads), 256>>>(s, p, N, 1.f / sqrtf((float)D)));
        STEP(5, mul(ppv, v, p, o));          /* O = V P: o_i = sum_j p(j, i) v_j */
        STEP(6, k_merge<<<dim3(N, (C + 255) / 256), 256>>>(o, t1, N, C, heads));
        STEP(7, mul(pproj, w_proj, t1, qkv));
        STEP(8, k_add<<<(unsigned)((NC + 255) / 256), 256>>>(y, qkv, NC));
        STEP(9, k_layernorm<<<N, T>>>(y, t1, g, b, C));
        STEP(10, mul(p1, w1, t1, hid));
        STEP(11, k_gelu<<<(unsigned)((4 * NC + 255) / 256), 256>>>(hid, 4 * NC));
        STEP(12, mul(p2, w2, hid, t1));
        STEP(13, k_add<<<(unsigned)((NC + 255) / 256), 256>>>(y, t1, NC));
    }
    cudaDeviceSynchronize();
    total = (now() - t0) / reps;
    { H *h = (H *)malloc(NC * sizeof *h); double sum = 0, sq = 0; cudaMemcpy(h, y, NC * sizeof *h, cudaMemcpyDeviceToHost); for (size_t i = 0; i < NC; i++) { double e = __half2float(h[i]); sum += e; sq += e * e; }
      printf("block N %d C %d heads %d: %.2f ms a block, checksum %.4f %.2f\n", N, C, heads, total, sum / NC, sq / NC); free(h); }
    if (prof) for (int i = 0; i < 14; i++) printf("  %-14s %7.3f ms\n", nm[i], tm[i] / reps);
    return 0;
}

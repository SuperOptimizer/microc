/* nvcc: -arch=sm_120 */
/* ptx.c pc_try: "if (c) { arithmetic; a store }" written without a branch (the arithmetic done whatever c is, the store
   and any load under the predicate, a load's register set to 0 first), and clamp_kind: a select of x and a number by a
   comparison of x with a number that is min or max (x < 64 ? x : 63, x < 0 ? 0 : x, x >= 5 ? x : 4, and unsigned). Each
   kernel's output against the host; the neighbours that are no clamp (a bound off by one more) must stay selects. */
#include <cuda_runtime.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

enum { N = 1024 };

__device__ static inline uint32_t pk(float lo, float hi)
{
    uint32_t a = __float_as_uint(lo), c = __float_as_uint(hi);
    a = (a & 0x7fffffffu) > 0x7f800000u ? a : a + 0x7fffu + (a >> 16 & 1u);
    c = (c & 0x7fffffffu) > 0x7f800000u ? c : c + 0x7fffu + (c >> 16 & 1u);
    return (a >> 16) | (c & 0xffff0000u);
}
static uint32_t hpk(float lo, float hi)
{
    uint32_t a, c;
    memcpy(&a, &lo, 4), memcpy(&c, &hi, 4);
    a = (a & 0x7fffffffu) > 0x7f800000u ? a : a + 0x7fffu + (a >> 16 & 1u);
    c = (c & 0x7fffffffu) > 0x7f800000u ? c : c + 0x7fffu + (c >> 16 & 1u);
    return (a >> 16) | (c & 0xffff0000u);
}

/* guarded stores into shared memory at an index that is negative for some threads, then read back */
__global__ void kst(const float *in, uint32_t *o)
{
    __shared__ uint32_t xs[N];
    const int t = threadIdx.x;
    for (int k = 0; k < N / 256; k++)
        xs[t + 256 * k] = 7u;
    __syncthreads();
    for (int k = 0; k < 4; k++) {
        const int e = t + 256 * k, s = e % 7 == 3 ? -1 : (e * 5) % N;
        const float lo = in[e], hi = in[(e + 1) % N];
        if (s >= 0) xs[s] = pk(lo, hi);
    }
    __syncthreads();
    for (int k = 0; k < N / 256; k++)
        o[t + 256 * k] = xs[t + 256 * k];
}

/* a guarded load in the block (out of bounds where the guard fails), and a store to global memory under the other way */
__global__ void kld(const float *in, float *o, int lim)
{
    const int t = blockIdx.x * blockDim.x + threadIdx.x;
    const int j = t * 3 - 700;
    float v = 1.5f;
    o[t] = 0.25f;
    if (j < 0 || j >= lim) {
    } else {
        const float x = in[j];
        o[t] = x * 2.0f + 3.0f; /* (exact but for one rounding, fused or not) */
    }
    if (!(t & 1)) o[N + t] = v * (float)t;
}

/* clamps */
__global__ void kcl(const int *in, int *o)
{
    const int t = blockIdx.x * blockDim.x + threadIdx.x, x = in[t];
    const unsigned u = (unsigned)x;
    const int64_t w = (int64_t)x * 3;
    int *r = o + 16 * t;
    r[0] = x < 64 ? x : 63;            /* min */
    r[1] = x < 0 ? 0 : x;              /* max */
    r[2] = x <= 9 ? x : 9;             /* min */
    r[3] = x >= 5 ? x : 4;             /* max(x, 4) */
    r[4] = x > -3 ? x : -2;            /* max(x, -2) */
    r[5] = x < 64 ? 63 : x;            /* max(x, 63) */
    r[6] = x > 10 ? 10 : x;            /* min(x, 10) */
    r[7] = x < 64 ? x : 62;            /* not a clamp */
    r[8] = x > 10 ? 9 : x;             /* not a clamp */
    r[9] = (int)(u < 100u ? u : 99u);  /* min.u32 */
    r[10] = (int)(u >= 7u ? u : 6u);   /* max.u32 */
    r[11] = (int)(w < 64 ? w : 63);    /* min.s64 */
    r[12] = (int)(w > 0 ? w : 1);      /* max.s64 */
    r[13] = x < -2147483647 ? x : -2147483647 - 1; /* x < INT_MIN + 1 ? x : INT_MIN: min */
    r[14] = (int)(u > 0xfffffffeu ? u : 0xfffffffeu); /* max.u32 */
    r[15] = x < 64 ? x : 64;           /* min */
}

static void hcl(int x, int *r)
{
    const unsigned u = (unsigned)x;
    const int64_t w = (int64_t)x * 3;
    r[0] = x < 64 ? x : 63;
    r[1] = x < 0 ? 0 : x;
    r[2] = x <= 9 ? x : 9;
    r[3] = x >= 5 ? x : 4;
    r[4] = x > -3 ? x : -2;
    r[5] = x < 64 ? 63 : x;
    r[6] = x > 10 ? 10 : x;
    r[7] = x < 64 ? x : 62;
    r[8] = x > 10 ? 9 : x;
    r[9] = (int)(u < 100u ? u : 99u);
    r[10] = (int)(u >= 7u ? u : 6u);
    r[11] = (int)(w < 64 ? w : 63);
    r[12] = (int)(w > 0 ? w : 1);
    r[13] = x < -2147483647 ? x : -2147483647 - 1;
    r[14] = (int)(u > 0xfffffffeu ? u : 0xfffffffeu);
    r[15] = x < 64 ? x : 64;
}

int main()
{
    static float hin[N], hld[2 * N];
    static uint32_t hst[N], want[N];
    static int hx[N], hc[16 * N];
    float *din, *dld;
    uint32_t *dst;
    int *dx, *dc, bad = 0;
    for (int i = 0; i < N; i++) {
        hin[i] = (float)(i * 37 % 101) * 0.173f - 4.0f;
        hx[i] = i == 0 ? -2147483647 - 1 : i == 1 ? 2147483647 : i == 2 ? -1 : i == 3 ? -2147483647 : (i * 7919) % 300 - 120;
    }
    hin[5] = 1e30f; /* (a large one: its rounding carries into the exponent) */
    cudaMalloc(&din, sizeof hin); cudaMalloc(&dld, sizeof hld); cudaMalloc(&dst, sizeof hst);
    cudaMalloc(&dx, sizeof hx); cudaMalloc(&dc, sizeof hc);
    cudaMemcpy(din, hin, sizeof hin, cudaMemcpyHostToDevice);
    cudaMemcpy(dx, hx, sizeof hx, cudaMemcpyHostToDevice);
    cudaMemset(dld, 0, sizeof hld);
    kst<<<1, 256>>>(din, dst);
    kld<<<N / 128, 128>>>(din, dld, N);
    kcl<<<N / 128, 128>>>(dx, dc);
    cudaMemcpy(hst, dst, sizeof hst, cudaMemcpyDeviceToHost);
    cudaMemcpy(hld, dld, sizeof hld, cudaMemcpyDeviceToHost);
    cudaMemcpy(hc, dc, sizeof hc, cudaMemcpyDeviceToHost);
    for (int i = 0; i < N; i++)
        want[i] = 7u;
    for (int e = 0; e < N; e++) /* (each slot is written by one e: 5 is prime to N) */
        if (e % 7 != 3)
            want[(e * 5) % N] = hpk(hin[e], hin[(e + 1) % N]);
    for (int i = 0; i < N; i++)
        if (hst[i] != want[i] && bad++ < 6)
            printf("kst %d: %08x, host %08x\n", i, hst[i], want[i]);
    for (int t = 0; t < N; t++) {
        const int j = t * 3 - 700;
        const float w = j < 0 || j >= N ? 0.25f : hin[j] * 2.0f + 3.0f, w2 = t & 1 ? 0.0f : 1.5f * (float)t;
        if ((hld[t] != w || hld[N + t] != w2) && bad++ < 6)
            printf("kld %d: %g %g, host %g %g\n", t, hld[t], hld[N + t], w, w2);
    }
    for (int t = 0; t < N; t++) {
        int r[16];
        hcl(hx[t], r);
        for (int k = 0; k < 16; k++)
            if (hc[16 * t + k] != r[k] && bad++ < 6)
                printf("kcl %d (x %d) [%d]: %d, host %d\n", t, hx[t], k, hc[16 * t + k], r[k]);
    }
    printf("%08x %08x %g %d %d\n", hst[0], hst[515], hld[300], hc[16 * 7 + 3], hc[16 * 3 + 13]);
    printf("predst: %s\n", bad ? "FAIL" : "ok");
    return 0;
}

/* Device code timed on a GPU, the same source built by mcc (on mcudahw) and by nvcc: bench/gpu/run.sh.
   Each kernel is launched REPS times between two cudaDeviceSynchronize, the best of TRIES such rounds is its
   time per launch; a sum of what it wrote goes with it, so that the two builds are seen to agree.
   Most kernels loop inside a thread: what is timed is the device's code, not the memory or the launch. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <cuda_runtime.h>

#define N (1 << 22)
#define TPB 256
#define W 2048 /* the stencil's and the matrix's side: W * W == N */
#define NBINS 1024

#define IDX int i = blockIdx.x * blockDim.x + threadIdx.x; if (i >= n) return

/* a histogram: lrintf and atomicAdd */
__global__ void k_hist(const float *a, unsigned *bins, int n)
{
    IDX;
    long b = lrintf(a[i] * 37.0f);
    atomicAdd(&bins[(unsigned)b % NBINS], 1u);
}

/* exp, a division, floor */
__global__ void k_mapexp(const float *a, float *o, int n)
{
    IDX;
    float x = a[i], s = 0.0f;
    int k;
    for (k = 1; k <= 8; k++) {
        float e = expf(-x * (float)k * 0.125f);
        s += floorf(e * 1000.0f) / (1.0f + x * (float)k);
    }
    o[i] = s;
}

/* a polynomial, by Horner, many times over */
__global__ void k_poly(const float *a, float *o, int n)
{
    IDX;
    float x = a[i] * 0.01f, s = 0.0f;
    int k;
    for (k = 0; k < 32; k++) {
        float p = 0.5f;
        p = p * x + 0.25f; p = p * x - 0.125f; p = p * x + 0.75f; p = p * x - 1.5f;
        p = p * x + 2.0f; p = p * x - 0.3f; p = p * x + 0.1f; p = p * x + 1.0f;
        s += p;
        x = x * 0.99f + 0.001f;
    }
    o[i] = s;
}

/* branches that depend on the data */
__global__ void k_branchy(const float *a, const unsigned *u, float *o, int n)
{
    IDX;
    float x = a[i], s = 0.0f;
    unsigned v = u[i];
    int k;
    for (k = 0; k < 32; k++) {
        if (v & 1) {
            if (x > 50.0f) s += x * 0.5f; else s -= x;
        } else if (v & 2)
            s = s * 0.75f + 1.0f;
        else if (x < s)
            x += 3.0f;
        else
            s += 0.125f;
        v = v >> 1 ^ (v & 1 ? 0xedb88320u : 0);
    }
    o[i] = s + x;
}

/* an integer hash: shifts, multiplications, rotations */
__global__ void k_hash(const unsigned *u, unsigned *o, int n)
{
    IDX;
    unsigned h = u[i];
    int k;
    for (k = 0; k < 64; k++) {
        h ^= h >> 16; h *= 0x85ebca6bu;
        h ^= h >> 13; h *= 0xc2b2ae35u;
        h ^= h >> 16;
        h = (h << 7 | h >> 25) + (unsigned)k;
    }
    o[i] = h;
}

/* 64-bit integers: a multiplicative generator with a division and a remainder */
__global__ void k_u64(const unsigned *u, unsigned long long *o, int n)
{
    IDX;
    unsigned long long h = u[i] | 1ull << 40, s = 0;
    int k;
    for (k = 0; k < 16; k++) {
        h = h * 6364136223846793005ull + 1442695040888963407ull;
        s += h / (unsigned long long)(k + 3) + h % 1000003ull;
    }
    o[i] = s;
}

/* a stencil of 5 points on a square */
__global__ void k_stencil(const float *a, float *o, int w)
{
    int x = blockIdx.x * blockDim.x + threadIdx.x, y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || y >= w)
        return;
    if (x == 0 || y == 0 || x == w - 1 || y == w - 1)
        o[y * w + x] = a[y * w + x];
    else
        o[y * w + x] = 0.2f * (a[y * w + x] + a[y * w + x - 1] + a[y * w + x + 1] + a[(y - 1) * w + x] + a[(y + 1) * w + x]);
}

/* a stencil of 49 points: two loops in a thread, addresses from two inductions */
__global__ void k_conv(const float *a, const float *wt, float *o, int w)
{
    int x = blockIdx.x * blockDim.x + threadIdx.x, y = blockIdx.y * blockDim.y + threadIdx.y, dx, dy;
    float s = 0.0f;
    if (x >= w || y >= w)
        return;
    if (x < 3 || y < 3 || x >= w - 3 || y >= w - 3) {
        o[y * w + x] = 0.0f;
        return;
    }
    for (dy = -3; dy <= 3; dy++)
        for (dx = -3; dx <= 3; dx++)
            s += a[(y + dy) * w + x + dx] * wt[(dy + 3) * 7 + dx + 3];
    o[y * w + x] = s;
}

/* a device function that is not inlined, called in a loop */
__device__ __attribute__((noinline)) float step(float x, float c, int k)
{
    float t = x * x - c;
    return k & 1 ? t * 0.5f + c : t * 0.25f - c;
}
__global__ void k_call(const float *a, float *o, int n)
{
    IDX;
    float x = a[i] * 0.01f, c = 0.3f;
    int k;
    for (k = 0; k < 32; k++)
        x = step(x, c, k);
    o[i] = x;
}

/* the Mandelbrot set: a loop that each thread leaves at its own time */
__global__ void k_mandel(unsigned *o, int w)
{
    int x = blockIdx.x * blockDim.x + threadIdx.x, y = blockIdx.y * blockDim.y + threadIdx.y, k;
    float cr, ci, zr = 0.0f, zi = 0.0f;
    if (x >= w || y >= w)
        return;
    cr = -2.0f + 3.0f * (float)x / (float)w;
    ci = -1.5f + 3.0f * (float)y / (float)w;
    for (k = 0; k < 64; k++) {
        float t = zr * zr - zi * zi + cr;
        zi = 2.0f * zr * zi + ci;
        zr = t;
        if (zr * zr + zi * zi > 4.0f)
            break;
    }
    o[y * w + x] = (unsigned)k;
}

/* double precision: sqrt, a division, the fused sum of products */
__global__ void k_dbl(const float *a, double *o, int n)
{
    IDX;
    double x = (double)a[i] + 1.0, s = 0.0;
    int k;
    for (k = 1; k <= 16; k++) {
        s += sqrt(x * (double)k) / (x + (double)k);
        x = x * 0.999 + s * 1e-3;
    }
    o[i] = s;
}

/* shared memory and barriers: each block sums its elements by halving */
__global__ void k_reduce(const float *a, float *o, int n)
{
    __shared__ float sh[TPB];
    int t = threadIdx.x, i = blockIdx.x * blockDim.x + t, s;
    sh[t] = i < n ? a[i] : 0.0f;
    __syncthreads();
    for (s = TPB / 2; s > 0; s >>= 1) {
        if (t < s)
            sh[t] += sh[t + s];
        __syncthreads();
    }
    if (t == 0)
        o[blockIdx.x] = sh[0];
}

/* bodies in shared memory: every thread against every body of its block's tile */
__global__ void k_nbody(const float *a, float *o, int n)
{
    __shared__ float px[TPB], py[TPB], pm[TPB];
    int t = threadIdx.x, i = blockIdx.x * blockDim.x + t, j, r;
    float x, y, fx = 0.0f, fy = 0.0f;
    px[t] = i < n ? a[i] : 0.0f;
    py[t] = i < n ? a[(i * 7 + 1) & (N - 1)] : 0.0f;
    pm[t] = 1.0f + (float)(i & 7);
    __syncthreads();
    x = px[t]; y = py[t];
    for (r = 0; r < 2; r++)
        for (j = 0; j < TPB; j++) {
            float dx = px[j] - x, dy = py[j] - y, d2 = dx * dx + dy * dy + 0.01f, inv = rsqrtf(d2);
            float f = pm[j] * inv * inv * inv;
            fx += f * dx; fy += f * dy;
        }
    if (i < n)
        o[i] = fx + fy;
}

/* a structure by value through device functions, and a local array */
struct V3 { float x, y, z; };
__device__ static V3 v3add(V3 a, V3 b) { V3 r; r.x = a.x + b.x; r.y = a.y + b.y; r.z = a.z + b.z; return r; }
__device__ static V3 v3cross(V3 a, V3 b)
{
    V3 r;
    r.x = a.y * b.z - a.z * b.y; r.y = a.z * b.x - a.x * b.z; r.z = a.x * b.y - a.y * b.x;
    return r;
}
__global__ void k_vec(const float *a, float *o, int n)
{
    IDX;
    V3 p, q, acc;
    float tab[8];
    int k;
    for (k = 0; k < 8; k++)
        tab[k] = a[i] * (float)(k + 1) * 0.001f;
    p.x = a[i] * 0.01f; p.y = 1.0f; p.z = 0.5f;
    q.x = 0.3f; q.y = p.x; q.z = -1.0f;
    acc.x = acc.y = acc.z = 0.0f;
    for (k = 0; k < 32; k++) {
        V3 c = v3cross(p, q);
        acc = v3add(acc, c);
        p = v3add(p, q);
        q.x = c.y * 0.01f + tab[k & 7]; q.y = c.z * 0.01f; q.z = c.x * 0.01f;
    }
    o[i] = acc.x + acc.y + acc.z;
}

/* integers of 32 bits: divisions and remainders by what is not a constant, a table in a switch */
__global__ void k_idiv(const unsigned *u, unsigned *o, int n)
{
    IDX;
    unsigned v = u[i], s = 0;
    int k, d = (int)(v & 1023) + 3;
    for (k = 0; k < 16; k++) {
        int q = (int)(v >> 1) / d, r = (int)(v >> 1) % (d + k);
        switch (r & 7) {
        case 0: s += (unsigned)q; break;
        case 1: s ^= (unsigned)r; break;
        case 2: s += 17; break;
        case 3: s -= (unsigned)q >> 3; break;
        case 4: s *= 3; break;
        default: s += (unsigned)(r & 7); break;
        }
        v = v * 1664525u + 1013904223u;
    }
    o[i] = s;
}

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static unsigned long long sum_bytes(const void *p, size_t n)
{
    const unsigned *w = (const unsigned *)p;
    unsigned long long h = 0;
    size_t i;
    for (i = 0; i < n / 4; i++)
        h = h * 1000003ull + w[i];
    return h;
}

/* float outputs: a sum that the last bits of a library function do not move much is of no use for seeing two
   builds agree bit for bit, so both are printed: the bits' hash and the plain sum */
static double sum_f(const float *p, size_t n)
{
    double s = 0;
    size_t i;
    for (i = 0; i < n; i++)
        if (p[i] == p[i] && p[i] - p[i] == 0)
            s += (double)p[i];
    return s;
}

#define TIME(name, reps, outp, outbytes, isf, ...)                                                   \
    do {                                                                                                 \
        double best = 1e30, t0;                                                                          \
        int tr, r;                                                                                       \
        if (only && strcmp(only, name) != 0)                                                             \
            break;                                                                                       \
        __VA_ARGS__;                                                                                     \
        cudaDeviceSynchronize();                                                                         \
        for (tr = 0; tr < tries; tr++) {                                                                 \
            t0 = now();                                                                                  \
            for (r = 0; r < reps; r++) {                                                                 \
                __VA_ARGS__;                                                                             \
            }                                                                                            \
            cudaDeviceSynchronize();                                                                     \
            t0 = (now() - t0) / reps;                                                                    \
            if (t0 < best)                                                                               \
                best = t0;                                                                               \
        }                                                                                                \
        cudaMemcpy(host, outp, outbytes, cudaMemcpyDeviceToHost);                                        \
        printf("%-8s %9.1f us  %016llx  %.6g\n", name, best * 1e6, sum_bytes(host, outbytes),            \
               isf ? sum_f((const float *)host, (outbytes) / 4) : 0.0);                                  \
    } while (0)

int main(int argc, char **argv)
{
    const char *only = argc > 1 && strcmp(argv[1], "all") != 0 ? argv[1] : 0;
    int tries = argc > 2 ? atoi(argv[2]) : 5, i;
    float *ha = (float *)malloc(N * sizeof(float)), *a, *o, *wt, hwt[49];
    unsigned *hu = (unsigned *)malloc(N * sizeof(unsigned)), *u, *ou, *bins;
    unsigned long long *o64;
    double *od;
    void *host = malloc(N * 8);
    unsigned seed = 12345;
    dim3 g2(W / 16, W / 16), b2(16, 16);
    int nb = (N + TPB - 1) / TPB;

    for (i = 0; i < N; i++) {
        seed = seed * 1664525u + 1013904223u;
        hu[i] = seed;
        ha[i] = (float)(seed >> 8) * (100.0f / 16777216.0f);
    }
    for (i = 0; i < 49; i++)
        hwt[i] = (float)((i * 5) % 11 - 5) * 0.03125f;
    cudaMalloc(&a, N * sizeof(float)); cudaMalloc(&o, N * sizeof(float)); cudaMalloc(&u, N * sizeof(unsigned));
    cudaMalloc(&ou, N * sizeof(unsigned)); cudaMalloc(&bins, NBINS * sizeof(unsigned)); cudaMalloc(&o64, N * 8);
    cudaMalloc(&od, N * 8); cudaMalloc(&wt, sizeof hwt);
    cudaMemcpy(a, ha, N * sizeof(float), cudaMemcpyHostToDevice);
    cudaMemcpy(u, hu, N * sizeof(unsigned), cudaMemcpyHostToDevice);
    cudaMemcpy(wt, hwt, sizeof hwt, cudaMemcpyHostToDevice);
    cudaMemset(bins, 0, NBINS * sizeof(unsigned));
    cudaMemset(o, 0, N * sizeof(float));

    TIME("hist", 20, bins, NBINS * sizeof(unsigned), 0, k_hist<<<nb, TPB>>>(a, bins, N));
    TIME("mapexp", 10, o, N * sizeof(float), 1, k_mapexp<<<nb, TPB>>>(a, o, N));
    TIME("poly", 10, o, N * sizeof(float), 1, k_poly<<<nb, TPB>>>(a, o, N));
    TIME("branchy", 10, o, N * sizeof(float), 1, k_branchy<<<nb, TPB>>>(a, u, o, N));
    TIME("hash", 10, ou, N * sizeof(unsigned), 0, k_hash<<<nb, TPB>>>(u, ou, N));
    TIME("u64", 10, o64, N * 8, 0, k_u64<<<nb, TPB>>>(u, o64, N));
    TIME("stencil", 20, o, N * sizeof(float), 1, k_stencil<<<g2, b2>>>(a, o, W));
    TIME("conv", 10, o, N * sizeof(float), 1, k_conv<<<g2, b2>>>(a, wt, o, W));
    TIME("call", 10, o, N * sizeof(float), 1, k_call<<<nb, TPB>>>(a, o, N));
    TIME("mandel", 10, ou, N * sizeof(unsigned), 0, k_mandel<<<g2, b2>>>(ou, W));
    TIME("dbl", 10, od, N * 8, 0, k_dbl<<<nb, TPB>>>(a, od, N));
    TIME("reduce", 20, o, nb * sizeof(float), 1, k_reduce<<<nb, TPB>>>(a, o, N));
    TIME("nbody", 10, o, N * sizeof(float), 1, k_nbody<<<nb, TPB>>>(a, o, N));
    TIME("vec", 10, o, N * sizeof(float), 1, k_vec<<<nb, TPB>>>(a, o, N));
    TIME("idiv", 10, ou, N * sizeof(unsigned), 0, k_idiv<<<nb, TPB>>>(u, ou, N));
    return 0;
}

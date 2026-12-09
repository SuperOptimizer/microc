/* erff, expm1f, log1pf, cbrtf, hypotf and fdimf in a kernel against the host's in doubles: Metal's library has none of
   them, and the translation brings its own (cuda/msl.c, the prelude), which are held to a millionth here. */
#include <stdio.h>
#include <math.h>
#include <cuda_runtime.h>
__global__ void k(const float *x, const float *y, float *o, int n)
{
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    o[i] = erff(x[i]); o[n + i] = expm1f(x[i]); o[2 * n + i] = log1pf(x[i]); o[3 * n + i] = cbrtf(x[i]); o[4 * n + i] = hypotf(x[i], y[i]); o[5 * n + i] = fdimf(x[i], y[i]);
}
int main(void)
{
    enum { N = 1 << 16 };
    static float hx[N], hy[N], ho[6 * N]; float *x, *y, *o; int i, j; const char *nm[6] = {"erf", "expm1", "log1p", "cbrt", "hypot", "fdim"};
    for (i = 0; i < N; i++) { float t = (float)i / N; hx[i] = i % 3 == 0 ? (t - .5f) * 12 : i % 3 == 1 ? (t - .5f) * 1e-3f : expf((t - .5f) * 40) * (i & 8 ? -1 : 1); hy[i] = (float)((i * 7919) % 1000 - 500) / 37.f; }
    cudaMalloc((void **)&x, sizeof hx); cudaMalloc((void **)&y, sizeof hy); cudaMalloc((void **)&o, sizeof ho);
    cudaMemcpy(x, hx, sizeof hx, cudaMemcpyHostToDevice); cudaMemcpy(y, hy, sizeof hy, cudaMemcpyHostToDevice);
    k<<<N / 256, 256>>>(x, y, o, N);
    cudaMemcpy(ho, o, sizeof ho, cudaMemcpyDeviceToHost);
    for (j = 0; j < 6; j++) { double worst = 0, wabs = 0; float at = 0;
        for (i = 0; i < N; i++) { double r = j == 0 ? erf((double)hx[i]) : j == 1 ? expm1((double)hx[i]) : j == 2 ? log1p((double)hx[i]) : j == 3 ? cbrt((double)hx[i]) : j == 4 ? hypot((double)hx[i], (double)hy[i]) : fdim((double)hx[i], (double)hy[i]);
            double g = ho[j * N + i], e;
            if (r != r) { if (g == g) { worst = 1e9; at = hx[i]; } continue; }
            if (fabs(r) > 3e38) { if (g != (float)r && !(g != g)) { if (fabs(g) < 3e38) { worst = 1e9; at = hx[i]; } } continue; }
            e = fabs(g - r) / (fabs(r) > 1e-37 ? fabs(r) : 1e-37); if (fabs(r) < 1e-37) e = fabs(g - r) < 1e-37 ? 0 : e;
            if (e > worst) { worst = e; at = hx[i]; } if (fabs(g - r) > wabs && fabs(r) < 1e30) wabs = fabs(g - r); }
        (void)at; (void)wabs; printf("%-6s %s\n", nm[j], worst < 1e-6 ? "ok" : "WRONG"); }
    return 0;
}

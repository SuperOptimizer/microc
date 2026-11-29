/* run CUBIN KERNEL N REPS [BLOCK] : load a cubin with the driver API, launch
 * KERNEL(const float *in, float *out, int n) REPS times, print a hash of out
 * per distinct result and how often it occurred. */
#include <cuda.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static unsigned long long fnv(const void *p, size_t n) {
    const unsigned char *b = p; unsigned long long h = 1469598103934665603ULL; size_t i;
    for (i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ULL; }
    return h;
}
#define CK(x) do { CUresult r_ = (x); if (r_) { const char *s_; cuGetErrorName(r_, &s_); printf("ERR %s at %s\n", s_, #x); return 2; } } while (0)
int main(int argc, char **argv) {
    CUdevice dev; CUcontext ctx; CUmodule mod; CUfunction fn; CUdeviceptr din, dout;
    FILE *f; long sz; char *img; int n, reps, block, i, r, nd = 0;
    float *in, *out; unsigned long long hs[16]; int cnt[16]; double ms = 0; struct timespec t0, t1;
    if (argc < 5) return 1;
    n = atoi(argv[3]); reps = atoi(argv[4]); block = argc > 5 ? atoi(argv[5]) : 256;
    f = fopen(argv[1], "rb"); if (!f) return 1;
    fseek(f, 0, SEEK_END); sz = ftell(f); rewind(f); img = malloc(sz + 1);
    if (fread(img, 1, sz, f) != (size_t)sz) return 1;
    img[sz] = 0;
    CK(cuInit(0)); CK(cuDeviceGet(&dev, 0)); CK(cuCtxCreate(&ctx, NULL, 0, dev));
    CK(cuModuleLoadData(&mod, img));
    CK(cuModuleGetFunction(&fn, mod, argv[2]));
    in = malloc(n * sizeof *in); out = malloc(n * sizeof *out);
    for (i = 0; i < n; i++) in[i] = (float)((i * 2654435761u) >> 8 & 0xffff) / 64.0f - 300.0f;
    CK(cuMemAlloc(&din, n * sizeof *in)); CK(cuMemAlloc(&dout, n * sizeof *out));
    CK(cuMemcpyHtoD(din, in, n * sizeof *in));
    for (r = 0; r < reps; r++) {
        void *args[3]; unsigned long long h;
        args[0] = &din; args[1] = &dout; args[2] = &n;
        CK(cuMemsetD32(dout, 0xdeadbeef, n));
        clock_gettime(CLOCK_MONOTONIC, &t0);
        CK(cuLaunchKernel(fn, (n + block - 1) / block, 1, 1, block, 1, 1, 0, 0, args, 0));
        CK(cuCtxSynchronize());
        clock_gettime(CLOCK_MONOTONIC, &t1);
        if (r) ms += (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
        CK(cuMemcpyDtoH(out, dout, n * sizeof *out));
        h = fnv(out, n * sizeof *out);
        for (i = 0; i < nd; i++) if (hs[i] == h) break;
        if (i == nd) { if (nd == 16) continue; hs[nd] = h; cnt[nd] = 0; nd++;
            if (nd <= 2) printf("  out[0..3] = %g %g %g %g  (in %g %g %g %g)\n", out[0], out[1], out[2], out[3], in[0], in[1], in[2], in[3]); }
        cnt[i]++;
    }
    for (i = 0; i < nd; i++) printf("hash %016llx x%d\n", hs[i], cnt[i]);
    if (reps > 1) printf("ms/launch %.3f\n", ms / (reps - 1));
    return 0;
}

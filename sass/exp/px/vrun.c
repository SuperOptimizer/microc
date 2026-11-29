/* vrun CUBIN NAMES: every kernel named in NAMES (first word of a line; (u64 out, u32 n)) on 4 blocks of 64
   threads; a line with the hash of its 256 output words */
#include <cuda.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CK(x) do { CUresult r_ = (x); if (r_) { const char *s_; cuGetErrorString(r_, &s_); printf("%s: %s: %s\n", argv[1], #x, s_); return 1; } } while (0)
int main(int argc, char **argv)
{
    CUdevice dev; CUcontext ctx; CUmodule mod; CUfunction f; CUdeviceptr d;
    static unsigned o[256], init[256]; static char img[1 << 26], line[4096];
    FILE *fp = fopen(argv[1], "rb"), *nf = argc > 2 ? fopen(argv[2], "r") : 0; unsigned n = 200, i;
    if (!fp || !nf || !fread(img, 1, sizeof img, fp)) return 2;
    for (i = 0; i < 256; i++) init[i] = 0xdeadbeef;
    CK(cuInit(0)); CK(cuDeviceGet(&dev, 0)); CK(cuCtxCreate(&ctx, 0, 0, dev));
    CK(cuModuleLoadData(&mod, img)); CK(cuMemAlloc(&d, sizeof o));
    while (fgets(line, sizeof line, nf)) {
        unsigned long h = 1469598103934665603ul; CUresult r;
        void *p[2]; p[0] = &d; p[1] = &n;
        line[strcspn(line, "\t\n")] = 0;
        if (cuModuleGetFunction(&f, mod, line)) continue; /* (a kernel the file does not have) */
        CK(cuMemcpyHtoD(d, init, sizeof init));
        r = cuLaunchKernel(f, 4, 1, 1, 64, 1, 1, 0, 0, p, 0);
        if (!r) r = cuCtxSynchronize();
        if (r) { const char *s; cuGetErrorString(r, &s); printf("%s FAULT %s\n", line, s); return 1; }
        CK(cuMemcpyDtoH(o, d, sizeof o));
        for (i = 0; i < 256; i++) h = (h ^ o[i]) * 1099511628211ul;
        printf("%s %016lx\n", line, h);
    }
    return 0;
}

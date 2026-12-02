/* krun CUBIN KERNEL [N]: a probe kernel (u64 out, u32 n) on 4 blocks of 64 threads (a kernel named ..._wT: of T
   threads, 1024 at most); the 4096 words of its output buffer (preset to 0xdeadbeef) as a hash and the first 8 */
#include <cuda.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CK(x) do { CUresult r_ = (x); if (r_) { const char *s_; cuGetErrorString(r_, &s_); printf("%s: %s: %s\n", argv[1], #x, s_); return 1; } } while (0)
int main(int argc, char **argv)
{
    CUdevice dev; CUcontext ctx; CUmodule mod; CUfunction f; CUdeviceptr d;
    static unsigned o[4096]; static char img[1 << 24];
    FILE *fp = fopen(argv[1], "rb"); unsigned n = argc > 3 ? (unsigned)atoi(argv[3]) : 200, i; unsigned long h = 1469598103934665603ul;
    const char *w = argc > 2 ? strstr(argv[2], "_w") : 0; unsigned nt = w && atoi(w + 2) > 0 && atoi(w + 2) <= 1024 ? (unsigned)atoi(w + 2) : 64;
    if (!fp || !fread(img, 1, sizeof img, fp)) return 2;
    for (i = 0; i < 4096; i++) o[i] = 0xdeadbeef;
    CK(cuInit(0)); CK(cuDeviceGet(&dev, 0)); CK(cuCtxCreate(&ctx, 0, 0, dev));
    CK(cuModuleLoadData(&mod, img)); CK(cuModuleGetFunction(&f, mod, argv[2]));
    CK(cuMemAlloc(&d, sizeof o)); CK(cuMemcpyHtoD(d, o, sizeof o));
    { void *p[] = {&d, &n}; CK(cuLaunchKernel(f, 4, 1, 1, nt, 1, 1, 0, 0, p, 0)); }
    CK(cuCtxSynchronize()); CK(cuMemcpyDtoH(o, d, sizeof o));
    for (i = 0; i < 4096; i++) h = (h ^ o[i]) * 1099511628211ul;
    printf("%s %s: %016lx  %x %x %x %x %x %x %x %x\n", argv[1], argv[2], h, o[0], o[1], o[2], o[3], o[4], o[5], o[6], o[7]);
    return 0;
}

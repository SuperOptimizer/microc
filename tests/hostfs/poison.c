/* poison: NVIDIA's driver through our dlopen with dirty memory under it. Before each driver call of the paths a CUDA program
   takes (cuInit, device, primary context, module from PTX, memory, copies, a launch, synchronise, NVML), 256 KB of the stack
   below the caller and the blocks malloc will give out next are filled with 0xA5, so that whatever the driver or our C library
   reads without having written (a field our glibc imitation leaves unset, a struct the caller did not clear) is 0xA5 bytes and
   not the zeros of fresh pages. The kernel adds 1 to each of n floats; the copy back is checked. Prints "poison: ok ..." and
   status 0, or the step that failed. Driver-API types are spelt out (no CUDA headers here). */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int rounds;

__attribute__((noinline)) static void dirty_stack(void)
{
    volatile unsigned char b[256 * 1024];
    memset((void *)b, 0xA5, sizeof b);
    b[0] = b[1];
}

static void dirty_heap(void)
{
    /* blocks of the sizes a driver asks for, filled and freed: malloc gives them out again dirty */
    static const size_t sz[] = {16, 24, 32, 48, 64, 96, 128, 256, 512, 1024, 4096, 16384, 65536, 262144};
    void *p[sizeof sz / sizeof sz[0] * 4];
    size_t i, n = 0;
    for (i = 0; i < sizeof sz / sizeof sz[0] * 4; i++) {
        p[n] = malloc(sz[i % (sizeof sz / sizeof sz[0])]);
        if (p[n])
            memset(p[n], 0xA5, sz[i % (sizeof sz / sizeof sz[0])]), n++;
    }
    while (n)
        free(p[--n]);
}

#define DIRTY() (dirty_heap(), dirty_stack(), rounds++)
#define CU(call, what)                                                                                                 \
    do {                                                                                                               \
        int e_;                                                                                                        \
        DIRTY();                                                                                                       \
        if ((e_ = (call)) != 0) {                                                                                      \
            printf("poison: %s: error %d\n", what, e_);                                                                \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (0)

static const char ptx[] = ".version 7.0\n.target sm_52\n.address_size 64\n"
                          ".visible .entry add1(.param .u64 p, .param .u32 n)\n{\n"
                          " .reg .u32 %r<5>; .reg .u64 %rd<4>; .reg .f32 %f<3>; .reg .pred %q;\n"
                          " ld.param.u64 %rd1, [p]; ld.param.u32 %r1, [n];\n"
                          " mov.u32 %r2, %ctaid.x; mov.u32 %r3, %ntid.x; mov.u32 %r4, %tid.x; mad.lo.u32 %r2, %r2, %r3, %r4;\n"
                          " setp.ge.u32 %q, %r2, %r1; @%q bra done;\n"
                          " cvta.to.global.u64 %rd1, %rd1; mul.wide.u32 %rd2, %r2, 4; add.u64 %rd3, %rd1, %rd2;\n"
                          " ld.global.f32 %f1, [%rd3]; add.f32 %f2, %f1, 0f3F800000; st.global.f32 [%rd3], %f2;\n"
                          "done:\n ret;\n}\n";

int main(void)
{
    void *h, *nv;
    int (*cuInit)(unsigned), (*cuDeviceGet)(int *, int), (*cuDevicePrimaryCtxRetain)(void **, int),
        (*cuCtxSetCurrent)(void *), (*cuModuleLoadData)(void **, const void *), (*cuModuleGetFunction)(void **, void *, const char *),
        (*cuMemAlloc)(unsigned long long *, size_t), (*cuMemcpyHtoD)(unsigned long long, const void *, size_t),
        (*cuMemcpyDtoH)(void *, unsigned long long, size_t), (*cuCtxSynchronize)(void), (*cuMemFree)(unsigned long long),
        (*cuLaunchKernel)(void *, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, void *, void **, void **),
        (*cuDevicePrimaryCtxRelease)(int), (*cuMemGetInfo)(size_t *, size_t *);
    void *ctx, *mod, *fn;
    int dev, k, bad = 0;
    unsigned n = 1 << 20;
    unsigned long long d;
    size_t fr = 0, tot = 0;
    float *x;
    void *args[2];
    DIRTY();
    h = dlopen("libcuda.so.1", RTLD_NOW);
    if (!h) {
        printf("poison: libcuda.so.1: %s\n", dlerror());
        return 2;
    }
#define SYM(v, name) (DIRTY(), *(void **)&v = dlsym(h, name), v ? 0 : (printf("poison: no %s\n", name), 1))
    if (SYM(cuInit, "cuInit") | SYM(cuDeviceGet, "cuDeviceGet") | SYM(cuDevicePrimaryCtxRetain, "cuDevicePrimaryCtxRetain") |
        SYM(cuCtxSetCurrent, "cuCtxSetCurrent") | SYM(cuModuleLoadData, "cuModuleLoadData") |
        SYM(cuModuleGetFunction, "cuModuleGetFunction") | SYM(cuMemAlloc, "cuMemAlloc_v2") | SYM(cuMemcpyHtoD, "cuMemcpyHtoD_v2") |
        SYM(cuMemcpyDtoH, "cuMemcpyDtoH_v2") | SYM(cuCtxSynchronize, "cuCtxSynchronize") | SYM(cuMemFree, "cuMemFree_v2") |
        SYM(cuLaunchKernel, "cuLaunchKernel") | SYM(cuDevicePrimaryCtxRelease, "cuDevicePrimaryCtxRelease_v2") |
        SYM(cuMemGetInfo, "cuMemGetInfo_v2"))
        return 1;
    CU(cuInit(0), "cuInit");
    CU(cuDeviceGet(&dev, 0), "cuDeviceGet");
    CU(cuDevicePrimaryCtxRetain(&ctx, dev), "cuDevicePrimaryCtxRetain");
    CU(cuCtxSetCurrent(ctx), "cuCtxSetCurrent");
    CU(cuMemGetInfo(&fr, &tot), "cuMemGetInfo");
    CU(cuModuleLoadData(&mod, ptx), "cuModuleLoadData (PTX through the driver's JIT)");
    CU(cuModuleGetFunction(&fn, mod, "add1"), "cuModuleGetFunction");
    x = (float *)malloc(n * sizeof *x);
    for (k = 0; k < (int)n; k++)
        x[k] = (float)k;
    CU(cuMemAlloc(&d, n * sizeof *x), "cuMemAlloc");
    CU(cuMemcpyHtoD(d, x, n * sizeof *x), "cuMemcpyHtoD");
    args[0] = &d;
    args[1] = &n;
    for (k = 0; k < 3; k++)
        CU(cuLaunchKernel(fn, (n + 255) / 256, 1, 1, 256, 1, 1, 0, 0, args, 0), "cuLaunchKernel");
    CU(cuCtxSynchronize(), "cuCtxSynchronize");
    CU(cuMemcpyDtoH(x, d, n * sizeof *x), "cuMemcpyDtoH");
    for (k = 0; k < (int)n; k++)
        bad += x[k] != (float)k + 3.f;
    CU(cuMemFree(d), "cuMemFree");
    CU(cuDevicePrimaryCtxRelease(dev), "cuDevicePrimaryCtxRelease");
    if (bad) {
        printf("poison: %d of %u results wrong\n", bad, n);
        return 1;
    }
    /* NVML: init, the count, the first device's name and memory, shutdown */
    DIRTY();
    nv = dlopen("libnvidia-ml.so.1", RTLD_NOW);
    if (nv) {
        int (*init)(void) = (int (*)(void))dlsym(nv, "nvmlInit_v2"), (*cnt)(unsigned *) = (int (*)(unsigned *))dlsym(nv, "nvmlDeviceGetCount_v2"),
            (*get)(unsigned, void **) = (int (*)(unsigned, void **))dlsym(nv, "nvmlDeviceGetHandleByIndex_v2"),
            (*name)(void *, char *, unsigned) = (int (*)(void *, char *, unsigned))dlsym(nv, "nvmlDeviceGetName"),
            (*shut)(void) = (int (*)(void))dlsym(nv, "nvmlShutdown");
        unsigned c = 0;
        void *nd;
        char nm[96] = "";
        if (!init || !cnt || !get || !name || !shut) {
            printf("poison: libnvidia-ml.so.1 lacks a function\n");
            return 1;
        }
        CU(init(), "nvmlInit");
        CU(cnt(&c), "nvmlDeviceGetCount");
        if (c) {
            CU(get(0, &nd), "nvmlDeviceGetHandleByIndex");
            CU(name(nd, nm, sizeof nm), "nvmlDeviceGetName");
        }
        CU(shut(), "nvmlShutdown");
        printf("poison: ok (%d dirty rounds; %u results right; %.1f of %.1f GB free; NVML: %u GPUs, %s)\n", rounds, n, fr / 1e9, tot / 1e9, c, nm);
    } else {
        printf("poison: ok (%d dirty rounds; %u results right; %.1f of %.1f GB free; no libnvidia-ml.so.1)\n", rounds, n, fr / 1e9, tot / 1e9);
    }
    return 0;
}

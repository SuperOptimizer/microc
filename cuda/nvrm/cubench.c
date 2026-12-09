/* cubench.c - the reference numbers: NVIDIA's libcuda (dlopen'ed, nothing of NVIDIA's needed to build) timed on the
   same cubin nvrmtool runs through our own RM path.
       cubench CUBIN [N]
   prints cuInit, context, cuModuleLoadData, then per launch: the host cost of cuLaunchKernel (N empty launches
   queued back to back), a launch + cuStreamSynchronize round trip, a sync on an idle stream, the same N launches
   as one CUDA graph (instantiate cost, and cuGraphLaunch + sync), and vadd's result. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef int CUresult;
typedef unsigned long long CUdeviceptr;
typedef void *H;

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static void *lib;
#define F(name, args) static CUresult(*name) args;
F(cuInit, (unsigned))
F(cuDeviceGet, (int *, int))
F(cuDevicePrimaryCtxRetain, (H *, int))
F(cuCtxSetCurrent, (H))
F(cuModuleLoadData, (H *, const void *))
F(cuModuleGetFunction, (H *, H, const char *))
F(cuMemAlloc_v2, (CUdeviceptr *, size_t))
F(cuMemcpyHtoD_v2, (CUdeviceptr, const void *, size_t))
F(cuMemcpyDtoH_v2, (void *, CUdeviceptr, size_t))
F(cuMemcpyDtoD_v2, (CUdeviceptr, CUdeviceptr, size_t))
F(cuLaunchKernel, (H, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, H, void **, void **))
F(cuStreamCreate, (H *, unsigned))
F(cuStreamSynchronize, (H))
F(cuCtxSynchronize, (void))
F(cuStreamBeginCapture_v2, (H, int))
F(cuStreamEndCapture, (H, H *))
F(cuGraphInstantiateWithFlags, (H *, H, unsigned long long))
F(cuGraphLaunch, (H, H))
F(cuEventCreate, (H *, unsigned))
F(cuEventRecord, (H, H))
F(cuEventSynchronize, (H))
F(cuEventElapsedTime, (float *, H, H))

/* under ioctlspy.so: its dump of the QMDs and pushbuffer words libcuda wrote (else nothing) */
static void spy_dump(const char *tag, unsigned bx, unsigned gx)
{
    void (*f)(const char *, unsigned, unsigned, int) = (void (*)(const char *, unsigned, unsigned, int))dlsym(RTLD_DEFAULT, "ioctlspy_dump_qmds");
    if (f)
        f(tag, bx, gx, getenv("SPY_MAX") ? atoi(getenv("SPY_MAX")) : 3);
}

static void ck(CUresult r, const char *what)
{
    if (r) {
        fprintf(stderr, "cubench: %s: error %d\n", what, r);
        exit(1);
    }
}
#define L(name) (*(void **)&name = dlsym(lib, #name), name ? (void)0 : (fprintf(stderr, "no %s\n", #name), exit(1)))

int main(int argc, char **argv)
{
    FILE *f;
    long sz;
    void *img;
    H ctx, mod, kv, ke, st, g, ge, e0, e1;
    CUdeviceptr a, b, c, big0, big1;
    int dev, n = 1 << 20, N = argc > 2 ? atoi(argv[2]) : 1000, i;
    float *h;
    double t0, t1;
    void *ka[4], *kz[1];
    CUdeviceptr zero = 0;
    if (argc < 2)
        return fprintf(stderr, "usage: cubench CUBIN [N]\n"), 2;
    f = fopen(argv[1], "rb");
    if (!f)
        return perror(argv[1]), 1;
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    img = malloc(sz);
    if (fread(img, 1, sz, f) != (size_t)sz)
        return 1;
    fclose(f);
    t0 = now();
    lib = dlopen("libcuda.so.1", RTLD_NOW);
    if (!lib)
        return fprintf(stderr, "%s\n", dlerror()), 1;
    L(cuInit); L(cuDeviceGet); L(cuDevicePrimaryCtxRetain); L(cuCtxSetCurrent); L(cuModuleLoadData);
    L(cuModuleGetFunction); L(cuMemAlloc_v2); L(cuMemcpyHtoD_v2); L(cuMemcpyDtoH_v2); L(cuMemcpyDtoD_v2); L(cuLaunchKernel);
    L(cuStreamCreate); L(cuStreamSynchronize); L(cuCtxSynchronize); L(cuStreamBeginCapture_v2); L(cuStreamEndCapture);
    L(cuGraphInstantiateWithFlags); L(cuGraphLaunch); L(cuEventCreate); L(cuEventRecord); L(cuEventSynchronize);
    L(cuEventElapsedTime);
    t1 = now();
    printf("dlopen libcuda            %9.3f ms\n", (t1 - t0) * 1e3);
    t0 = now();
    ck(cuInit(0), "cuInit");
    t1 = now();
    printf("cuInit                    %9.3f ms\n", (t1 - t0) * 1e3);
    t0 = now();
    ck(cuDeviceGet(&dev, 0), "device");
    ck(cuDevicePrimaryCtxRetain(&ctx, dev), "ctx");
    ck(cuCtxSetCurrent(ctx), "ctx current");
    ck(cuCtxSynchronize(), "ctx sync");
    t1 = now();
    printf("primary context           %9.3f ms\n", (t1 - t0) * 1e3);
    t0 = now();
    ck(cuModuleLoadData(&mod, img), "cuModuleLoadData");
    ck(cuModuleGetFunction(&kv, mod, "vadd"), "vadd");
    ck(cuModuleGetFunction(&ke, mod, "empty"), "empty");
    t1 = now();
    printf("cuModuleLoadData+2 funcs  %9.3f ms (%ld bytes)\n", (t1 - t0) * 1e3, sz);
    ck(cuStreamCreate(&st, 1), "stream");
    ck(cuMemAlloc_v2(&a, n * 4), "alloc");
    ck(cuMemAlloc_v2(&b, n * 4), "alloc");
    ck(cuMemAlloc_v2(&c, n * 4), "alloc");
    h = malloc(n * 4);
    for (i = 0; i < n; i++)
        h[i] = i;
    ck(cuMemcpyHtoD_v2(a, h, n * 4), "h2d");
    for (i = 0; i < n; i++)
        h[i] = 2 * i + 1;
    ck(cuMemcpyHtoD_v2(b, h, n * 4), "h2d");
    ka[0] = &a, ka[1] = &b, ka[2] = &c, ka[3] = &n;
    kz[0] = &zero;
    ck(cuLaunchKernel(kv, n / 256, 1, 1, 256, 1, 1, 0, st, ka, 0), "vadd");
    ck(cuStreamSynchronize(st), "sync");
    ck(cuMemcpyDtoH_v2(h, c, n * 4), "d2h");
    for (i = 0; i < n; i++)
        if (h[i] != 3.0f * i + 1)
            break;
    printf("vadd                      %s (%d of %d right)\n", i == n ? "ok" : "WRONG", i, n);
    /* warm */
    for (i = 0; i < 100; i++)
        cuLaunchKernel(ke, 1, 1, 1, 32, 1, 1, 0, st, kz, 0);
    cuStreamSynchronize(st);
    t0 = now();
    for (i = 0; i < N; i++)
        cuLaunchKernel(ke, 1, 1, 1, 32, 1, 1, 0, st, kz, 0);
    t1 = now();
    printf("cuLaunchKernel (queued)   %9.3f us each (%d)\n", (t1 - t0) * 1e6 / N, N);
    ck(cuStreamSynchronize(st), "sync");
    t1 = now();
    printf("  ..all %d done           %9.3f us each (GPU-bound rate)\n", N, (t1 - t0) * 1e6 / N);
    t0 = now();
    for (i = 0; i < 1000; i++) {
        cuLaunchKernel(ke, 1, 1, 1, 32, 1, 1, 0, st, kz, 0);
        cuStreamSynchronize(st);
    }
    t1 = now();
    printf("launch+sync round trip    %9.3f us\n", (t1 - t0) * 1e6 / 1000);
    t0 = now();
    for (i = 0; i < 10000; i++)
        cuStreamSynchronize(st);
    t1 = now();
    printf("sync, idle stream         %9.3f us\n", (t1 - t0) * 1e6 / 10000);
    spy_dump("stream", 32, 1);
    t0 = now();
    ck(cuStreamBeginCapture_v2(st, 2 /* relaxed */), "capture");
    for (i = 0; i < N; i++)
        cuLaunchKernel(ke, 1, 1, 1, 32, 1, 1, 0, st, kz, 0);
    ck(cuStreamEndCapture(st, &g), "end capture");
    ck(cuGraphInstantiateWithFlags(&ge, g, 0), "instantiate");
    t1 = now();
    printf("graph of %d: capture+inst %9.3f ms\n", N, (t1 - t0) * 1e3);
    ck(cuGraphLaunch(ge, st), "graph launch");
    ck(cuStreamSynchronize(st), "sync");
    t0 = now();
    for (i = 0; i < 20; i++)
        ck(cuGraphLaunch(ge, st), "graph launch");
    t1 = now();
    printf("cuGraphLaunch (host)      %9.3f us per graph, %.3f us per kernel\n", (t1 - t0) * 1e6 / 20, (t1 - t0) * 1e6 / 20 / N);
    ck(cuStreamSynchronize(st), "sync");
    t1 = now();
    printf("  ..graph run (GPU)       %9.3f us per graph, %.3f us per kernel\n", (t1 - t0) * 1e6 / 20, (t1 - t0) * 1e6 / 20 / N);
    spy_dump("graph", 32, 1);
    {
        /* follow the chain of the graph's QMDs in device memory (where the CPU cannot see them) */
        unsigned long long (*fd)(void) = (unsigned long long (*)(void))dlsym(RTLD_DEFAULT, "ioctlspy_first_dep");
        unsigned char q[384];
        unsigned long long a = fd ? fd() : 0;
        int k, j;
        for (k = 0; a && k < 4; k++) {
            unsigned dp;
            if (cuMemcpyDtoH_v2(q, a, 384)) {
                printf("QMD graphdev: cannot read 0x%llx\n", a);
                break;
            }
            printf("QMD graphdev at 0x%llx: ", a);
            for (j = 0; j < 384; j++)
                printf("%02x", q[j]);
            printf("\n");
            memcpy(&dp, q + 48, 4);
            a = (unsigned long long)dp << 8;
        }
    }
    /* device-to-device bandwidth (the memory clock question: P0 vs P2) */
    if (!cuMemAlloc_v2(&big0, 1u << 30) && !cuMemAlloc_v2(&big1, 1u << 30)) {
        float ms;
        cuEventCreate(&e0, 0);
        cuEventCreate(&e1, 0);
        cuMemcpyDtoD_v2(big1, big0, 1u << 30);
        cuCtxSynchronize();
        cuEventRecord(e0, 0);
        for (i = 0; i < 10; i++)
            cuMemcpyDtoD_v2(big1, big0, 1u << 30);
        cuEventRecord(e1, 0);
        cuEventSynchronize(e1);
        cuEventElapsedTime(&ms, e0, e1);
        printf("DtoD copy 1 GiB           %9.1f GB/s (read+write)\n", 2.0 * 10 * (1u << 30) / (ms * 1e-3) / 1e9);
    }
    return 0;
}

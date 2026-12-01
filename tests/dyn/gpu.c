/* NVIDIA's driver library, which is built for the GNU C library, loaded by our dlopen: from a static program and
   from a dynamically linked one the same way (its imports are answered from the table of glibcabi.c in both).
   Without an argument the library is only loaded and its entry points looked up: no device is touched. With
   "init": cuInit and the devices' names and memory (no context is made, so no device memory is used); with
   "ctx": also a context on the first device, a megabyte of its memory set by the device and read back (the driver
   starts its threads for that); with "nvml": libnvidia-ml.so.1 the same way. */
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
int main(int argc, char **argv)
{
    void *lib = dlopen("libcuda.so.1", RTLD_NOW | RTLD_GLOBAL);
    int (*init)(unsigned), (*count)(int *), (*get)(int *, int), (*name)(char *, int, int);
    int (*mem)(size_t *, int);
    int r, n = 0, i;
    if (!lib) {
        printf("dlopen: %s\n", dlerror());
        return 1;
    }
    init = (int (*)(unsigned))dlsym(lib, "cuInit");
    count = (int (*)(int *))dlsym(lib, "cuDeviceGetCount");
    get = (int (*)(int *, int))dlsym(lib, "cuDeviceGet");
    name = (int (*)(char *, int, int))dlsym(lib, "cuDeviceGetName");
    mem = (int (*)(size_t *, int))dlsym(lib, "cuDeviceTotalMem_v2");
    if (!init || !count || !get || !name || !mem) {
        printf("dlsym: %s\n", dlerror());
        return 1;
    }
    printf("libcuda loaded\n");
    if (argc > 1 && !strcmp(argv[1], "nvml")) {
        void *ml = dlopen("libnvidia-ml.so.1", RTLD_NOW);
        int (*mlinit)(void), (*mlcount)(unsigned *), (*mlshut)(void);
        unsigned c = 0;
        if (!ml) {
            printf("dlopen: %s\n", dlerror());
            return 1;
        }
        mlinit = (int (*)(void))dlsym(ml, "nvmlInit_v2");
        mlcount = (int (*)(unsigned *))dlsym(ml, "nvmlDeviceGetCount_v2");
        mlshut = (int (*)(void))dlsym(ml, "nvmlShutdown");
        printf("libnvidia-ml loaded\n");
        if (argc > 2 && mlinit && mlcount && mlshut) {
            r = mlinit();
            printf("nvmlInit: %d\n", r);
            if (!r) {
                mlcount(&c);
                printf("nvml devices: %u\n", c);
                mlshut();
            }
        }
        return 0;
    }
    if (argc < 2 || (strcmp(argv[1], "init") && strcmp(argv[1], "ctx")))
        return 0;
    r = init(0);
    printf("cuInit: %d\n", r);
    if (r)
        return 1;
    count(&n);
    printf("devices: %d\n", n);
    for (i = 0; i < n; i++) {
        char buf[256];
        int dev = 0;
        size_t bytes = 0;
        get(&dev, i);
        name(buf, sizeof buf, dev);
        mem(&bytes, dev);
        printf("device %d: %s, %lu MB\n", i, buf, (unsigned long)(bytes >> 20));
    }
    if (n > 0 && !strcmp(argv[1], "ctx")) {
        int (*create)(void **, unsigned, int) = (int (*)(void **, unsigned, int))dlsym(lib, "cuCtxCreate_v2");
        int (*destroy)(void *) = (int (*)(void *))dlsym(lib, "cuCtxDestroy_v2");
        int (*alloc)(unsigned long long *, size_t) = (int (*)(unsigned long long *, size_t))dlsym(lib, "cuMemAlloc_v2");
        int (*set)(unsigned long long, unsigned char, size_t) = (int (*)(unsigned long long, unsigned char, size_t))dlsym(lib, "cuMemsetD8_v2");
        int (*toh)(void *, unsigned long long, size_t) = (int (*)(void *, unsigned long long, size_t))dlsym(lib, "cuMemcpyDtoH_v2");
        int (*mfree)(unsigned long long) = (int (*)(unsigned long long))dlsym(lib, "cuMemFree_v2");
        static unsigned char host[1 << 20];
        unsigned long long p = 0;
        void *ctx = 0;
        size_t k, good = 0;
        int dev = 0;
        if (!create || !destroy || !alloc || !set || !toh || !mfree) {
            printf("dlsym: %s\n", dlerror());
            return 1;
        }
        get(&dev, 0);
        r = create(&ctx, 0, dev);
        printf("cuCtxCreate: %d\n", r);
        if (r)
            return 1;
        r = alloc(&p, sizeof host);
        r = r ? r : set(p, 0x5a, sizeof host);
        r = r ? r : toh(host, p, sizeof host);
        for (k = 0; k < sizeof host; k++)
            good += host[k] == 0x5a;
        printf("device memory: %d, %lu bytes as set\n", r, (unsigned long)good);
        mfree(p);
        printf("cuCtxDestroy: %d\n", destroy(ctx));
    }
    return 0;
}

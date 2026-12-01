/* NVIDIA's driver library, which is built for the GNU C library, loaded by our dlopen: from a static program and
   from a dynamically linked one the same way (its imports are answered from the table of glibcabi.c in both).
   Without an argument the library is only loaded and its entry points looked up: no device is touched. With
   "init": cuInit and the devices' names and memory (no context is made, so no device memory is used); with
   "nvml": libnvidia-ml.so.1 the same way (it has thread-local storage). */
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
    if (argc < 2 || strcmp(argv[1], "init"))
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
    return 0;
}

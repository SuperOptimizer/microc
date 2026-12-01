/* gpuinfo: what nvidia-smi says about the GPUs, from a static program of this C library. A container that
   NVIDIA's run time starts gets the driver's libraries (libcuda.so.1, libnvidia-ml.so.1) and nvidia-smi from
   the host; nvidia-smi is a glibc program and does not run in a root file system without glibc, the libraries
   load with our dlopen (src/dl.c; dlcheck says what one imports that it lacks). Each GPU that CUDA sees, by
   the driver API: name, compute capability, multiprocessors, memory (total and free), clocks, PCI bus, UUID;
   then NVML's view when libnvidia-ml.so.1 loads (driver version, every physical GPU, MIG mode, temperature,
   power, utilisation, memory as the board sees it; a MIG slice's container may be refused some of these, as
   nvidia-smi is). CUDA_VISIBLE_DEVICES applies to the CUDA part as to any CUDA program.
       gpuinfo        the report
       gpuinfo -L     one line per CUDA device, as nvidia-smi -L
       gpuinfo -V     the revision it was built from (GPUINFO_REV; mkhostfs.sh gives the tree's)
   Each image's gpuinfo differs from every other's by its revision: on RunPod (2026-12-01) something outside the
   container killed (SIGKILL, while every thread was in the kernel) one exact build of this file on every host
   tried, and the same program with one byte more at the end of the file ran; tests/hostfs/gpukill.md.
   Status: 0 when at least one CUDA device answered, 1 when the driver is there and sees none, 2 without
   libcuda.so.1. */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef GPUINFO_REV
#define GPUINFO_REV "unknown"
#endif
const char gpuinfo_rev[] = "gpuinfo " GPUINFO_REV;

typedef int (*cu_i)(unsigned);
typedef int (*cu_pi)(int *);
typedef int (*cu_get)(int *, int);
typedef int (*cu_name)(char *, int, int);
typedef int (*cu_mem)(size_t *, int);
typedef int (*cu_attr)(int *, int, int);
typedef int (*cu_uuid)(unsigned char *, int);
typedef int (*cu_retain)(void **, int);
typedef int (*cu_release)(int);
typedef int (*cu_setctx)(void *);
typedef int (*cu_meminfo)(size_t *, size_t *);
typedef int (*cu_err)(int, const char **);

typedef struct { unsigned long long total, free, used; } nvml_mem;
typedef struct { unsigned gpu, memory; } nvml_util;
typedef int (*nv_v)(void);
typedef int (*nv_str)(char *, unsigned);
typedef int (*nv_pi)(int *);
typedef int (*nv_pu)(unsigned *);
typedef int (*nv_handle)(unsigned, void **);
typedef int (*nv_dstr)(void *, char *, unsigned);
typedef int (*nv_dmem)(void *, nvml_mem *);
typedef int (*nv_dtemp)(void *, int, unsigned *);
typedef int (*nv_du)(void *, unsigned *);
typedef int (*nv_dutil)(void *, nvml_util *);
typedef int (*nv_dmig)(void *, unsigned *, unsigned *);
typedef const char *(*nv_errs)(int);

/* CU_DEVICE_ATTRIBUTE_* */
enum { A_CLOCK = 13, A_SMS = 16, A_PCI_BUS = 33, A_PCI_DEV = 34, A_MEMCLOCK = 36, A_BUSWIDTH = 37, A_PCI_DOMAIN = 50, A_MAJOR = 75, A_MINOR = 76 };

static void *sym(void *h, const char *n) { return h ? dlsym(h, n) : 0; }

static int cuda(int list)
{
    void *h = dlopen("libcuda.so.1", RTLD_NOW);
    cu_i init;
    cu_pi version, count;
    cu_get get;
    cu_name name;
    cu_mem total;
    cu_attr attr;
    cu_uuid uuid;
    cu_retain retain;
    cu_release release;
    cu_setctx setctx;
    cu_meminfo meminfo;
    cu_err errstr;
    int v = 0, n = 0, i, e;
    if (!h) {
        printf("cuda: libcuda.so.1 not loaded (%s): no NVIDIA driver in this container?\n", dlerror());
        return 2;
    }
    init = (cu_i)sym(h, "cuInit");
    version = (cu_pi)sym(h, "cuDriverGetVersion");
    count = (cu_pi)sym(h, "cuDeviceGetCount");
    get = (cu_get)sym(h, "cuDeviceGet");
    name = (cu_name)sym(h, "cuDeviceGetName");
    total = (cu_mem)sym(h, "cuDeviceTotalMem_v2");
    attr = (cu_attr)sym(h, "cuDeviceGetAttribute");
    uuid = (cu_uuid)sym(h, "cuDeviceGetUuid_v2");
    if (!uuid) uuid = (cu_uuid)sym(h, "cuDeviceGetUuid");
    retain = (cu_retain)sym(h, "cuDevicePrimaryCtxRetain");
    release = (cu_release)sym(h, "cuDevicePrimaryCtxRelease_v2");
    setctx = (cu_setctx)sym(h, "cuCtxSetCurrent");
    meminfo = (cu_meminfo)sym(h, "cuMemGetInfo_v2");
    errstr = (cu_err)sym(h, "cuGetErrorString");
    if (!init || !version || !count || !get || !name || !total || !attr) {
        printf("cuda: libcuda.so.1 lacks a driver API function\n");
        return 2;
    }
    if ((e = init(0)) != 0) {
        const char *s = "?";
        if (errstr) errstr(e, &s);
        printf("cuda: cuInit: error %d (%s)\n", e, s);
        return 1;
    }
    version(&v);
    count(&n);
    if (!list) printf("cuda: driver API %d.%d, %d device%s\n", v / 1000, v % 1000 / 10, n, n == 1 ? "" : "s");
    for (i = 0; i < n; i++) {
        int d = 0, sms = 0, ma = 0, mi = 0, clk = 0, mclk = 0, bus = 0, pbus = 0, pdev = 0, pdom = 0, k;
        char nm[256] = "?";
        unsigned char u[16];
        size_t tot = 0, fr = 0, all = 0;
        void *ctx = 0;
        get(&d, i);
        name(nm, sizeof nm, d);
        total(&tot, d);
        attr(&sms, A_SMS, d);
        attr(&ma, A_MAJOR, d);
        attr(&mi, A_MINOR, d);
        attr(&clk, A_CLOCK, d);
        attr(&mclk, A_MEMCLOCK, d);
        attr(&bus, A_BUSWIDTH, d);
        attr(&pbus, A_PCI_BUS, d);
        attr(&pdev, A_PCI_DEV, d);
        attr(&pdom, A_PCI_DOMAIN, d);
        memset(u, 0, sizeof u);
        if (uuid) uuid(u, d);
        if (list) {
            printf("GPU %d: %s (UUID: GPU-", i, nm);
            for (k = 0; k < 16; k++) printf("%02x%s", u[k], k == 3 || k == 5 || k == 7 || k == 9 ? "-" : "");
            printf(")\n");
            continue;
        }
        if (retain && setctx && meminfo && retain(&ctx, d) == 0) {
            setctx(ctx);
            meminfo(&fr, &all);
            if (release) release(d);
        }
        printf("gpu %d: %s, sm_%d%d, %d SMs, %.2f GB", i, nm, ma, mi, sms, tot / 1e9);
        if (all) printf(" (%.2f free)", fr / 1e9);
        printf(", %d MHz, memory %d MHz x %d bit, pci %04x:%02x:%02x.0, uuid GPU-", clk / 1000, mclk / 1000, bus, pdom, pbus, pdev);
        for (k = 0; k < 16; k++) printf("%02x%s", u[k], k == 3 || k == 5 || k == 7 || k == 9 ? "-" : "");
        printf("\n");
    }
    return n > 0 ? 0 : 1;
}

static void nvml(void)
{
    void *h = dlopen("libnvidia-ml.so.1", RTLD_NOW);
    nv_v init, shut;
    nv_str drv;
    nv_pi cudav;
    nv_pu count;
    nv_handle handle;
    nv_dstr name;
    nv_dmem mem;
    nv_dtemp temp;
    nv_du power, limit;
    nv_dutil util;
    nv_dmig mig;
    nv_errs es;
    char s[96] = "?";
    int cv = 0, e;
    unsigned n = 0, i;
    if (!h) {
        printf("nvml: libnvidia-ml.so.1 not loaded (%s)\n", dlerror());
        return;
    }
    init = (nv_v)sym(h, "nvmlInit_v2");
    shut = (nv_v)sym(h, "nvmlShutdown");
    drv = (nv_str)sym(h, "nvmlSystemGetDriverVersion");
    cudav = (nv_pi)sym(h, "nvmlSystemGetCudaDriverVersion_v2");
    count = (nv_pu)sym(h, "nvmlDeviceGetCount_v2");
    handle = (nv_handle)sym(h, "nvmlDeviceGetHandleByIndex_v2");
    name = (nv_dstr)sym(h, "nvmlDeviceGetName");
    mem = (nv_dmem)sym(h, "nvmlDeviceGetMemoryInfo");
    temp = (nv_dtemp)sym(h, "nvmlDeviceGetTemperature");
    power = (nv_du)sym(h, "nvmlDeviceGetPowerUsage");
    limit = (nv_du)sym(h, "nvmlDeviceGetPowerManagementLimit");
    util = (nv_dutil)sym(h, "nvmlDeviceGetUtilizationRates");
    mig = (nv_dmig)sym(h, "nvmlDeviceGetMigMode");
    es = (nv_errs)sym(h, "nvmlErrorString");
    if (!init || !count || !handle) {
        printf("nvml: libnvidia-ml.so.1 lacks a function\n");
        return;
    }
    if ((e = init()) != 0) {
        printf("nvml: nvmlInit: %s\n", es ? es(e) : "error");
        return;
    }
    if (drv) drv(s, sizeof s);
    if (cudav) cudav(&cv);
    count(&n);
    printf("nvml: driver %s, CUDA %d.%d, %u GPU%s\n", s, cv / 1000, cv % 1000 / 10, n, n == 1 ? "" : "s");
    for (i = 0; i < n; i++) {
        void *d = 0;
        char nm[96] = "?";
        nvml_mem m;
        nvml_util ut;
        unsigned t = 0, p = 0, pl = 0, cur = 0, pend = 0;
        if (handle(i, &d) != 0) continue;
        if (name) name(d, nm, sizeof nm);
        printf("nvml %u: %s", i, nm);
        if (mig && mig(d, &cur, &pend) == 0) printf(", MIG %s", cur ? "on" : "off");
        if (mem && (e = mem(d, &m)) == 0) printf(", memory %.2f of %.2f GB used", m.used / 1e9, m.total / 1e9);
        else if (mem) printf(", memory: %s", es ? es(e) : "refused");
        if (temp && temp(d, 0, &t) == 0) printf(", %u C", t);
        if (power && power(d, &p) == 0) printf(", %u W", p / 1000);
        if (limit && limit(d, &pl) == 0) printf(" of %u W", pl / 1000);
        if (util && util(d, &ut) == 0) printf(", utilisation %u%% (memory %u%%)", ut.gpu, ut.memory);
        printf("\n");
    }
    if (shut) shut();
}

int main(int argc, char **argv)
{
    int list = argc > 1 && !strcmp(argv[1], "-L"), st;
    if (argc > 1 && !strcmp(argv[1], "-V")) {
        printf("%s\n", gpuinfo_rev);
        return 0;
    }
    if (argc > 1 && !list) {
        fprintf(stderr, "usage: gpuinfo [-L | -V]\n");
        return 2;
    }
    st = cuda(list);
    if (!list) nvml();
    return st;
}

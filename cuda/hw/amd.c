/* amd.c: mcudahw on an AMD GPU - the driver's functions (hw.h's table) made of our own: the GPU through the kernel's
   KFD (cuda/amd/kfd.c), the kernels' PTX compiled by cuda/amd/pg_*.c. drv.c takes these instead of NVIDIA's driver with
   MCUDA_BACKEND=amd, or when there is no NVIDIA driver and the KFD has a GPU.

   What the driver API calls a cubin is here an HSA code object (pg_save): cuLinkComplete makes it of the PTX texts,
   cuModuleLoadData loads it (or PTX text, compiled first). Every allocation is one the CPU sees too (an APU's memory,
   coherent; a dGPU's when its BAR shows it), so copies and memsets are the CPU's, after the work before them is done:
   streams are one queue, run in order (each dispatch waits for the one before). */
#include "../amd/kfd.h"
#include "../amd/pg.h"
#include "hw.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static struct amd_dev *devs;
static int ndev;
static struct gcn_target tgt[HW_MAXDEV];
static long long last[HW_MAXDEV]; /* the last dispatch on each device, -1 none */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static char why[256];

static int cur(void)
{
    int d = hw_cur();
    return d >= 0 && d < ndev ? d : 0;
}
static struct amd_dev *D(void) { return &devs[cur()]; }

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + 1e-9 * (double)ts.tv_nsec;
}

/* ---- printf from kernels: records in a buffer (pg_lower.c's lower_printf), printed when the work is done ---- */
#define PF_SIZE (4u << 20)
static unsigned *pfbuf[HW_MAXDEV];

/* the arguments lie in the record each on its natural alignment: 32-bit integers (and narrower ones, promoted),
   64-bit ones for l / ll / z, doubles, pointers (as cuda/ptxops.c's do_vprintf) */
static void pf_one(const char *fmt, const unsigned char *buf)
{
    unsigned long off = 0;
    char spec[40], out[400];
    if (!fmt)
        return;
    while (*fmt) {
        int n = 0, wide = 0;
        if (*fmt != '%') {
            fputc(*fmt++, stdout);
            continue;
        }
        spec[n++] = *fmt++;
        while (*fmt && strchr("-+ #0123456789.", *fmt) && n < 30)
            spec[n++] = *fmt++;
        while (*fmt == 'l' || *fmt == 'h' || *fmt == 'z' || *fmt == 'j' || *fmt == 't') {
            if (*fmt != 'h')
                wide = 1;
            fmt++;
        }
        if (!*fmt)
            break;
        if (off + 8 > PG_PRINTF_ARGS && *fmt != '%') {
            fputs("(printf: more arguments than are kept)", stdout);
            return;
        }
        switch (*fmt) {
        case '%':
            fputc('%', stdout);
            break;
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'c':
            if (wide) {
                unsigned long long v;
                off = (off + 7) & ~7ul;
                memcpy(&v, buf + off, 8);
                off += 8;
                spec[n++] = 'l';
                spec[n++] = 'l';
                spec[n++] = *fmt;
                spec[n] = 0;
                snprintf(out, sizeof out, spec, v);
            } else {
                unsigned v;
                off = (off + 3) & ~3ul;
                memcpy(&v, buf + off, 4);
                off += 4;
                spec[n++] = *fmt;
                spec[n] = 0;
                if (*fmt == 'd' || *fmt == 'i')
                    snprintf(out, sizeof out, spec, (int)v);
                else
                    snprintf(out, sizeof out, spec, v);
            }
            fputs(out, stdout);
            break;
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
            double v;
            off = (off + 7) & ~7ul;
            memcpy(&v, buf + off, 8);
            off += 8;
            spec[n++] = *fmt;
            spec[n] = 0;
            snprintf(out, sizeof out, spec, v);
            fputs(out, stdout);
            break;
        }
        case 's': case 'p': {
            unsigned long long v;
            off = (off + 7) & ~7ul;
            memcpy(&v, buf + off, 8);
            off += 8;
            if (*fmt == 's') {
                spec[n++] = 's';
                spec[n] = 0;
                snprintf(out, sizeof out, spec, v ? (const char *)(size_t)v : "(null)");
            } else
                snprintf(out, sizeof out, "0x%llx", v);
            fputs(out, stdout);
            break;
        }
        default:
            fputc(*fmt, stdout);
        }
        fmt++;
    }
}

static void pf_flush(int d)
{
    unsigned used, at = 0;
    unsigned char *b;
    if (!pfbuf[d])
        return;
    used = __atomic_load_n(&pfbuf[d][0], __ATOMIC_ACQUIRE);
    if (!used)
        return;
    if (used > pfbuf[d][1])
        used = pfbuf[d][1];
    b = (unsigned char *)pfbuf[d] + 16;
    {
        /* the records in the order of the threads (by block x, then thread z y x; each thread's in the order it
           wrote them), as the CPU run time has them: the lanes of a wave write theirs together */
        unsigned n = 0, i, j;
        unsigned long long *key = (unsigned long long *)malloc((used / 16 + 1) * sizeof *key);
        unsigned *pos = (unsigned *)malloc((used / 16 + 1) * sizeof *pos);
        while (key && pos && at + 16 <= used) {
            unsigned size, ok;
            memcpy(&size, b + at, 4);
            memcpy(&ok, b + at + 4, 4);
            if ((size & 0xffff) < 16)
                break;
            if (ok & 1) {
                key[n] = (unsigned long long)(size >> 16) << 32 | ok >> 1;
                pos[n++] = at;
            }
            at += size & 0xffff;
        }
        for (i = 1; i < n; i++) { /* (stable) */
            unsigned long long k = key[i];
            unsigned p = pos[i];
            for (j = i; j > 0 && key[j - 1] > k; j--)
                key[j] = key[j - 1], pos[j] = pos[j - 1];
            key[j] = k, pos[j] = p;
        }
        for (i = 0; i < n; i++) {
            unsigned long long fmt;
            memcpy(&fmt, b + pos[i] + 8, 8);
            pf_one((const char *)(size_t)fmt, b + pos[i] + 16);
        }
        free(key), free(pos);
    }
    fflush(stdout);
    memset(b, 0, used);
    pfbuf[d][0] = 0;
}

/* everything before is done (0, or 999 when the queue has failed) */
static int drain_dev(int d)
{
    long long id;
    pthread_mutex_lock(&lock);
    id = last[d];
    pthread_mutex_unlock(&lock);
    if (id >= 0 && amd_wait(&devs[d], id) < 0) {
        fprintf(stderr, "mcuda: amd: the GPU's queue failed (a kernel faulted)\n");
        return 999; /* CUDA_ERROR_UNKNOWN */
    }
    pthread_mutex_lock(&lock);
    pf_flush(d);
    if (pfbuf[d] && pfbuf[d][2]) { /* a kernel trapped (pg_lower.c) */
        pfbuf[d][2] = 0;
        pthread_mutex_unlock(&lock);
        return 719; /* CUDA_ERROR_LAUNCH_FAILED */
    }
    pthread_mutex_unlock(&lock);
    return 0;
}
static int drain(void)
{
    return drain_dev(cur());
}

/* ---- devices ---- */
static CUresult a_Init(unsigned f)
{
    const char *w;
    int i;
    (void)f;
    if (devs)
        return 0;
    if (!amd_open(&devs, &ndev, &w)) {
        snprintf(why, sizeof why, "%s", w ? w : "no AMD GPU");
        return 100;
    }
    if (ndev > HW_MAXDEV)
        ndev = HW_MAXDEV;
    for (i = 0; i < ndev; i++) {
        if (!gcn_target_of(devs[i].gfxv, &tgt[i])) {
            snprintf(why, sizeof why, "%s: not a GPU this compiler knows", devs[i].name);
            return 100;
        }
        last[i] = -1;
    }
    return 0;
}
static CUresult a_DriverGetVersion(int *v) { *v = 12080; return 0; }
static CUresult a_DeviceGetCount(int *n) { *n = ndev; return 0; }
static CUresult a_DeviceGet(CUdevice *d, int i) { if (i < 0 || i >= ndev) return 101; *d = i; return 0; }
static CUresult a_DeviceGetName(char *b, int n, CUdevice d)
{
    if (d < 0 || d >= ndev)
        return 101;
    snprintf(b, (size_t)n, "AMD %s (%u CUs, mcc)", devs[d].name, devs[d].cu_count);
    return 0;
}
static CUresult a_DeviceGetUuid(void *u, CUdevice d)
{
    memset(u, 0, 16);
    memcpy(u, &devs[d].gpu_id, 4);
    memcpy((char *)u + 4, "AMDmcc", 6);
    return 0;
}
static unsigned long long sysmem(void)
{
    long pages = sysconf(_SC_PHYS_PAGES), ps = sysconf(_SC_PAGESIZE);
    return pages > 0 && ps > 0 ? (unsigned long long)pages * (unsigned long long)ps : 1ull << 32;
}
static CUresult a_DeviceTotalMem(size_t *b, CUdevice d)
{
    *b = (size_t)(devs[d].local_mem ? devs[d].local_mem : sysmem() / 2);
    return 0;
}
static int cc_major(void)
{
    const char *e = getenv("MCUDA_AMD_CC");
    return e && e[0] ? atoi(e) / 10 : 8;
}
static int cc_minor(void)
{
    const char *e = getenv("MCUDA_AMD_CC");
    return e && e[0] ? atoi(e) % 10 : 6;
}
static CUresult a_DeviceGetAttribute(int *v, int a, CUdevice d)
{
    struct amd_dev *x;
    if (d < 0 || d >= ndev)
        return 101;
    x = &devs[d];
    switch (a) {
    case 1: *v = 1024; break;
    case 2: case 3: *v = 1024; break;
    case 4: *v = 64; /* (the hardware has 1024; CUDA programs know 64) */ break;
    case 5: *v = 2147483647; break;
    case 6: case 7: *v = 65535; break;
    case 8: *v = 65536; break;
    case 9: *v = 65536; break;
    case 10: *v = x->wave_size; break;
    case 11: *v = 2147483647; break;
    case 12: *v = 65536; break;
    case 13: *v = (int)x->max_engine_clk * 1000; break;
    case 14: *v = 512; break;
    case 15: *v = 1; break;
    case 16: *v = (int)x->cu_count; break;
    case 18: *v = x->local_mem == 0; break;
    case 19: *v = 1; break;
    case 31: *v = 1; break;
    case 36: *v = 1000000; break;
    case 37: *v = 128; break;
    case 38: *v = 4 << 20; break;
    case 39: *v = 2048; break;
    case 41: *v = 1; break;
    case 75: *v = cc_major(); break;
    case 76: *v = cc_minor(); break;
    case 81: *v = 65536; break;
    case 82: *v = 65536; break;
    case 83: *v = 1; break;
    case 89: *v = 1; break;
    case 97: *v = 65536; break;
    case 106: *v = 32; break;
    default: *v = 0;
    }
    return 0;
}
static CUresult a_PrimaryCtxRetain(CUhandle *c, CUdevice d) { *c = (CUhandle)(size_t)(d + 1); return 0; }
static CUresult a_PrimaryCtxSetFlags(CUdevice d, unsigned f) { (void)d, (void)f; return 0; }
static CUresult a_PrimaryCtxGetState(CUdevice d, unsigned *f, int *a) { (void)d; *f = 0; *a = 1; return 0; }
static CUresult a_CtxSetCurrent(CUhandle c) { (void)c; return 0; }
static CUresult a_CtxEnablePeerAccess(CUhandle c, unsigned f) { (void)c, (void)f; return 0; }
static CUresult a_CtxDisablePeerAccess(CUhandle c) { (void)c; return 0; }
static CUresult a_DeviceCanAccessPeer(int *v, CUdevice a, CUdevice b) { (void)a, (void)b; *v = 0; return 0; }
static CUresult a_DeviceGetP2PAttribute(int *v, int a, CUdevice x, CUdevice y) { (void)a, (void)x, (void)y; *v = 0; return 0; }
static CUresult a_CtxSynchronize(void)
{
    int d, r = 0;
    for (d = 0; d < ndev; d++)
        if (!r)
            r = drain_dev(d);
    return r;
}
static CUresult a_CtxGetStreamPriorityRange(int *lo, int *hi) { if (lo) *lo = 0; if (hi) *hi = 0; return 0; }

/* ---- memory ---- */
static int memkind(void)
{
    static int gtt = -1;   /* (MCUDA_AMD_GTT=1: device memory in system memory too, as on an APU without local memory) */
    if (gtt < 0)
        gtt = getenv("MCUDA_AMD_GTT") && getenv("MCUDA_AMD_GTT")[0] == '1';
    return D()->local_mem && !gtt ? AMD_MEM_DEVICE : AMD_MEM_HOST; /* (an APU: system memory, coherent) */
}
static CUresult a_MemAlloc(CUdeviceptr *p, size_t n)
{
    void *m = amd_alloc(D(), n ? n : 1, memkind());
    if (!m)
        return 2;
    *p = (CUdeviceptr)(size_t)m;
    return 0;
}
extern const char *amd_dispatch_names[1024];
extern unsigned long long amd_dispatch_args[1024][16];
extern const void *amd_dispatch_ka[1024];
extern unsigned amd_dispatch_nka[1024], amd_dispatch_grid[1024][2];
static CUresult a_MemFree(CUdeviceptr p)
{
    if (!p)
        return 0;
    drain();
    amd_free(D(), (void *)(size_t)p);
    return 0;
}
static CUresult a_MemHostAlloc(void **p, size_t n, unsigned f)
{
    (void)f;
    *p = amd_alloc(D(), n ? n : 1, AMD_MEM_HOST);
    return *p ? 0 : 2;
}
static CUresult a_MemFreeHost(void *p)
{
    drain();
    amd_free(D(), p);
    return 0;
}
static CUresult a_MemAllocManaged(CUdeviceptr *p, size_t n, unsigned f)
{
    void *m;
    (void)f;
    m = amd_alloc(D(), n ? n : 1, AMD_MEM_HOST);
    if (!m)
        return 2;
    *p = (CUdeviceptr)(size_t)m;
    return 0;
}
static CUresult a_MemGetInfo(size_t *fr, size_t *tot)
{
    size_t t;
    a_DeviceTotalMem(&t, cur());
    if (tot)
        *tot = t;
    if (fr)
        *fr = t / 4 * 3;
    return 0;
}
static CUresult a_MemGetAddressRange(CUdeviceptr *base, size_t *size, CUdeviceptr p)
{
    size_t n = 0;
    void *b = amd_range((void *)(size_t)p, &n);
    if (!b)
        return 1;
    if (base)
        *base = (CUdeviceptr)(size_t)b;
    if (size)
        *size = n;
    return 0;
}
static CUresult a_StreamIsCapturing(CUhandle s, int *v) { (void)s; *v = 0; return 0; }
static CUresult a_MemHostRegister(void *p, size_t n, unsigned f) { (void)p, (void)n, (void)f; return 0; }
static CUresult a_MemHostUnregister(void *p) { (void)p; return 0; }
static CUresult a_MemHostGetDevicePointer(CUdeviceptr *d, void *p, unsigned f) { (void)f; *d = (CUdeviceptr)(size_t)p; return 0; }
static CUresult a_MemHostGetFlags(unsigned *f, void *p) { (void)p; *f = 0; return 0; }
static CUresult a_PointerGetAttribute(void *v, int a, CUdeviceptr p)
{
    size_t n = 0;
    void *b = amd_range((void *)(size_t)p, &n);
    switch (a) {
    case 1: /* CONTEXT */
        *(CUhandle *)v = (CUhandle)(size_t)(cur() + 1);
        return b ? 0 : 1;
    case 2: /* MEMORY_TYPE: device */
        *(unsigned *)v = b ? 2 : 1;
        return 0;
    case 3: /* DEVICE_POINTER */
    case 4: /* HOST_POINTER */
        *(void **)v = (void *)(size_t)p;
        return 0;
    case 9: /* DEVICE_ORDINAL */
        *(int *)v = cur();
        return 0;
    case 12: /* RANGE_START_ADDR */
        *(CUdeviceptr *)v = (CUdeviceptr)(size_t)b;
        return b ? 0 : 1;
    case 13: /* RANGE_SIZE */
        *(size_t *)v = n;
        return b ? 0 : 1;
    case 14: /* MAPPED */
        *(int *)v = b != 0;
        return 0;
    }
    return 1;
}
static CUresult cpy(void *d, const void *s, size_t n)
{
    int r = drain();
    if (r)
        return r;
    if (n)
        memmove(d, s, n);
    return 0;
}
static CUresult a_MemcpyHtoD(CUdeviceptr d, const void *s, size_t n) { return cpy((void *)(size_t)d, s, n); }
static CUresult a_MemcpyDtoH(void *d, CUdeviceptr s, size_t n) { return cpy(d, (void *)(size_t)s, n); }
static CUresult a_MemcpyDtoD(CUdeviceptr d, CUdeviceptr s, size_t n) { return cpy((void *)(size_t)d, (void *)(size_t)s, n); }
static CUresult a_MemcpyHtoDAsync(CUdeviceptr d, const void *s, size_t n, CUhandle st) { (void)st; return a_MemcpyHtoD(d, s, n); }
static CUresult a_MemcpyDtoHAsync(void *d, CUdeviceptr s, size_t n, CUhandle st) { (void)st; return a_MemcpyDtoH(d, s, n); }
static CUresult a_MemcpyDtoDAsync(CUdeviceptr d, CUdeviceptr s, size_t n, CUhandle st) { (void)st; return a_MemcpyDtoD(d, s, n); }
static CUresult a_MemcpyPeer(CUdeviceptr d, CUhandle dc, CUdeviceptr s, CUhandle sc, size_t n)
{
    (void)dc, (void)sc;
    a_CtxSynchronize();
    memmove((void *)(size_t)d, (void *)(size_t)s, n);
    return 0;
}
static CUresult a_MemcpyPeerAsync(CUdeviceptr d, CUhandle dc, CUdeviceptr s, CUhandle sc, size_t n, CUhandle st)
{
    (void)st;
    return a_MemcpyPeer(d, dc, s, sc, n);
}
static CUresult a_Memcpy2DUnaligned(const struct HwMemcpy2D *m)
{
    size_t y;
    const char *s = m->srcMemoryType == 1 ? (const char *)m->srcHost : (const char *)(size_t)m->srcDevice;
    char *d = m->dstMemoryType == 1 ? (char *)m->dstHost : (char *)(size_t)m->dstDevice;
    int r = drain();
    if (r)
        return r;
    if (m->srcMemoryType == 4 || m->dstMemoryType == 4) { /* (unified: either pointer) */
        if (!s)
            s = m->srcHost ? (const char *)m->srcHost : (const char *)(size_t)m->srcDevice;
        if (!d)
            d = m->dstHost ? (char *)m->dstHost : (char *)(size_t)m->dstDevice;
    }
    s += m->srcY * m->srcPitch + m->srcXInBytes;
    d += m->dstY * m->dstPitch + m->dstXInBytes;
    for (y = 0; y < m->Height; y++)
        memmove(d + y * m->dstPitch, s + y * m->srcPitch, m->WidthInBytes);
    return 0;
}
static CUresult a_Memcpy2DAsync(const struct HwMemcpy2D *m, CUhandle s) { (void)s; return a_Memcpy2DUnaligned(m); }
static CUresult a_MemsetD8(CUdeviceptr d, unsigned char v, size_t n)
{
    int r = drain();
    if (!r)
        memset((void *)(size_t)d, v, n);
    return r;
}
static CUresult a_MemsetD8Async(CUdeviceptr d, unsigned char v, size_t n, CUhandle s) { (void)s; return a_MemsetD8(d, v, n); }
static CUresult a_MemsetD2D8(CUdeviceptr d, size_t pitch, unsigned char v, size_t w, size_t h)
{
    size_t y;
    int r = drain();
    if (r)
        return r;
    for (y = 0; y < h; y++)
        memset((char *)(size_t)d + y * pitch, v, w);
    return 0;
}
static CUresult a_MemsetD2D8Async(CUdeviceptr d, size_t pitch, unsigned char v, size_t w, size_t h, CUhandle s)
{
    (void)s;
    return a_MemsetD2D8(d, pitch, v, w, h);
}

/* ---- streams and events: one queue per device, in order ---- */
struct stream { unsigned flags; int prio; };
struct event { double t; int dev; };
static CUresult a_StreamCreateWithPriority(CUhandle *s, unsigned f, int p)
{
    struct stream *x = (struct stream *)calloc(1, sizeof *x);
    x->flags = f;
    x->prio = p;
    *s = x;
    return 0;
}
static CUresult a_StreamGetPriority(CUhandle s, int *p) { *p = s ? ((struct stream *)s)->prio : 0; return 0; }
static CUresult a_StreamGetFlags(CUhandle s, unsigned *f) { *f = s ? ((struct stream *)s)->flags : 0; return 0; }
static CUresult a_StreamDestroy(CUhandle s) { drain(); free(s); return 0; }
static CUresult a_StreamSynchronize(CUhandle s) { (void)s; return drain(); }
static CUresult a_StreamQuery(CUhandle s)
{
    long long id;
    int d = cur(), r;
    (void)s;
    pthread_mutex_lock(&lock);
    id = last[d];
    pthread_mutex_unlock(&lock);
    if (id < 0)
        return 0;
    r = amd_done(&devs[d], id);
    return r > 0 ? 0 : r < 0 ? 999 : 600; /* CUDA_ERROR_NOT_READY */
}
static CUresult a_StreamWaitEvent(CUhandle s, CUhandle e, unsigned f) { (void)s, (void)e, (void)f; return 0; }
static CUresult a_EventCreate(CUhandle *e, unsigned f)
{
    (void)f;
    *e = calloc(1, sizeof(struct event));
    return *e ? 0 : 2;
}
static CUresult a_EventDestroy(CUhandle e) { free(e); return 0; }
static CUresult a_EventRecordWithFlags(CUhandle e, CUhandle s, unsigned f)
{
    int r = drain();
    (void)s, (void)f;
    ((struct event *)e)->t = now();
    ((struct event *)e)->dev = cur();
    return r;
}
static CUresult a_EventQuery(CUhandle e) { (void)e; return 0; }
static CUresult a_EventSynchronize(CUhandle e) { (void)e; return 0; }
static CUresult a_EventElapsedTime(float *ms, CUhandle a, CUhandle b)
{
    *ms = (float)((((struct event *)b)->t - ((struct event *)a)->t) * 1e3);
    return 0;
}
static CUresult a_StreamBeginCapture(CUhandle s, int m) { (void)s, (void)m; return 801; }
static CUresult a_StreamEndCapture(CUhandle s, CUhandle *g) { (void)s, (void)g; return 801; }
static CUresult a_GraphInstantiate(CUhandle *e, CUhandle g, unsigned long long f) { (void)e, (void)g, (void)f; return 801; }
static CUresult a_GraphLaunch(CUhandle e, CUhandle s) { (void)e, (void)s; return 801; }
static CUresult a_GraphExecDestroy(CUhandle e) { (void)e; return 0; }
static CUresult a_GraphDestroy(CUhandle g) { (void)g; return 0; }

/* ---- modules ---- */
struct func;
struct module {
    struct pg_program p;
    int dev;
    void **code;        /* each kernel's descriptor and code (AMD_MEM_CODE) */
    void **gmem;        /* each global's memory */
    unsigned long long *gtab; /* (device memory) their addresses */
    struct func *f;
};
struct func {
    struct module *m;
    int k;
    int maxdyn;
};

static int load(struct module *m)
{
    int i;
    struct amd_dev *d = &devs[m->dev];
    m->code = (void **)calloc((size_t)m->p.nk + 1, sizeof(void *));
    m->gmem = (void **)calloc((size_t)m->p.ng + 1, sizeof(void *));
    m->f = (struct func *)calloc((size_t)m->p.nk + 1, sizeof *m->f);
    for (i = 0; i < m->p.nk; i++) {
        /* (and a page more: the instruction prefetch reads past the end) */
        m->code[i] = amd_alloc(d, (size_t)m->p.k[i].size + 4096, AMD_MEM_CODE);
        if (!m->code[i])
            return 2;
        memcpy(m->code[i], m->p.k[i].code, (size_t)m->p.k[i].size);
        m->f[i].m = m;
        m->f[i].k = i;
        m->f[i].maxdyn = 48 * 1024;
    }
    for (i = 0; i < m->p.ng; i++) {
        struct pg_global *g = &m->p.g[i];
        if (g->ext) {
            fprintf(stderr, "mcuda: amd: the device global %s is declared and defined nowhere\n", g->name);
            return 218;
        }
        m->gmem[i] = amd_alloc(d, g->size ? g->size : 1, memkind());
        if (!m->gmem[i])
            return 2;
        if (g->init)
            memcpy(m->gmem[i], g->init, g->size);
        else
            memset(m->gmem[i], 0, g->size);
    }
    m->gtab = (unsigned long long *)amd_alloc(d, (size_t)m->p.ng * 8 + 8, memkind());
    if (!m->gtab)
        return 2;
    for (i = 0; i < m->p.ng; i++)
        m->gtab[i] = (unsigned long long)(size_t)m->gmem[i];
    return 0;
}

/* (one compile at a time: the AMD compiler (cuda/amd/pg_*.c) keeps state in statics - register-name rings, the statement
   being lowered, the block sort's keys - and a program that loads modules from several threads (nwc) had kernels
   compiled with another's state: wrong code, GPU faults far outside every allocation) */
static pthread_mutex_t compile_lock = PTHREAD_MUTEX_INITIALIZER;
static CUresult compile(const char *const *texts, int n, struct pg_program *p, char *log, size_t loglen)
{
    char w[256];
    int ok;
    pthread_mutex_lock(&compile_lock);
    ok = pg_compile(&tgt[cur()], texts, n, p, w);
    pthread_mutex_unlock(&compile_lock);
    if (!ok) {
        if (log && loglen)
            snprintf(log, loglen, "%s", w);
        fprintf(stderr, "mcuda: amd: %s\n", w);
        return 218; /* CUDA_ERROR_INVALID_PTX */
    }
    return 0;
}

static CUresult modload(CUhandle *mod, const void *image, char *log, size_t loglen)
{
    struct module *m = (struct module *)calloc(1, sizeof *m);
    CUresult r;
    m->dev = cur();
    if (!memcmp(image, PG_MAGIC, 8) || !memcmp(image, "\x7f" "ELF", 4)) {
        /* (a code object of pg_save's: its section headers last, so it ends with them; or a blob, whose size is in
           what it holds) */
        size_t size = 1ull << 40;
        if (((const unsigned char *)image)[0] == 0x7f) {
            unsigned long long shoff;
            unsigned short shnum;
            memcpy(&shoff, (const char *)image + 40, 8);
            memcpy(&shnum, (const char *)image + 60, 2);
            size = (size_t)(shoff + 64ull * shnum);
        }
        if (!pg_load((const unsigned char *)image, size, &m->p)) {
            free(m);
            return 200; /* CUDA_ERROR_INVALID_IMAGE */
        }
    } else {
        const char *t = (const char *)image;
        r = compile(&t, 1, &m->p, log, loglen);
        if (r) {
            free(m);
            return r;
        }
    }
    r = load(m);
    if (r) {
        free(m);
        return r;
    }
    *mod = m;
    return 0;
}
static CUresult a_ModuleLoadData(CUhandle *mod, const void *image) { return modload(mod, image, 0, 0); }
static CUresult a_ModuleLoadDataEx(CUhandle *mod, const void *image, unsigned n, int *opt, void **val)
{
    char *log = 0;
    size_t loglen = 0;
    unsigned i;
    for (i = 0; i < n; i++) {
        if (opt[i] == 5)
            log = (char *)val[i];
        else if (opt[i] == 6)
            loglen = (size_t)val[i];
    }
    if (log && loglen)
        log[0] = 0;
    return modload(mod, image, log, loglen);
}
static CUresult a_ModuleUnload(CUhandle h)
{
    struct module *m = (struct module *)h;
    int i;
    if (!m)
        return 0;
    drain_dev(m->dev);
    for (i = 0; i < m->p.nk; i++)
        if (m->code && m->code[i])
            amd_free(&devs[m->dev], m->code[i]);
    for (i = 0; i < m->p.ng; i++)
        if (m->gmem && m->gmem[i])
            amd_free(&devs[m->dev], m->gmem[i]);
    if (m->gtab)
        amd_free(&devs[m->dev], m->gtab);
    pg_free(&m->p);
    free(m->code), free(m->gmem), free(m->f), free(m);
    return 0;
}
static CUresult a_ModuleGetFunction(CUhandle *f, CUhandle h, const char *name)
{
    struct module *m = (struct module *)h;
    int i;
    for (i = 0; i < m->p.nk; i++)
        if (!strcmp(m->p.k[i].name, name)) {
            *f = &m->f[i];
            return 0;
        }
    return 500; /* CUDA_ERROR_NOT_FOUND */
}
static CUresult a_ModuleGetGlobal(CUdeviceptr *p, size_t *size, CUhandle h, const char *name)
{
    struct module *m = (struct module *)h;
    int i;
    for (i = 0; i < m->p.ng; i++)
        if (!strcmp(m->p.g[i].name, name)) {
            if (p)
                *p = (CUdeviceptr)(size_t)m->gmem[i];
            if (size)
                *size = m->p.g[i].size;
            return 0;
        }
    return 500;
}

/* linking: the PTX texts kept, and compiled together at the end */
struct link {
    char **t;
    int n;
    unsigned char *blob;
};
static CUresult a_LinkCreate(unsigned n, int *opt, void **val, CUhandle *l)
{
    unsigned i;
    for (i = 0; i < n; i++)
        if (opt[i] == 3 || opt[i] == 5) /* (the logs: empty) */
            if (val[i] && i + 1 < n && (size_t)val[i + 1])
                ((char *)val[i])[0] = 0;
    *l = calloc(1, sizeof(struct link));
    return 0;
}
static CUresult a_LinkAddData(CUhandle h, int type, void *data, size_t size, const char *name, unsigned n, int *opt, void **val)
{
    struct link *l = (struct link *)h;
    (void)name, (void)n, (void)opt, (void)val;
    if (type != 1)
        return 1;
    l->t = (char **)realloc(l->t, (size_t)(l->n + 1) * sizeof(char *));
    l->t[l->n] = (char *)malloc(size + 1);
    memcpy(l->t[l->n], data, size);
    l->t[l->n][size] = 0;
    l->n++;
    return 0;
}
static CUresult a_LinkComplete(CUhandle h, void **cubin, size_t *size)
{
    struct link *l = (struct link *)h;
    struct pg_program p;
    CUresult r = compile((const char *const *)l->t, l->n, &p, 0, 0);
    if (r)
        return r;
    free(l->blob);
    pg_save(&p, &l->blob, size);
    pg_free(&p);
    *cubin = l->blob;
    return 0;
}
static CUresult a_LinkDestroy(CUhandle h)
{
    struct link *l = (struct link *)h;
    int i;
    if (!l)
        return 0;
    for (i = 0; i < l->n; i++)
        free(l->t[i]);
    free(l->t);
    free(l->blob);
    free(l);
    return 0;
}

/* ---- launching ---- */
#define KA_SLOTS 256
#define KA_SIZE 8192
static unsigned char *ka[HW_MAXDEV];
static long long ka_id[HW_MAXDEV][KA_SLOTS];
static int ka_next[HW_MAXDEV];
static void *lmem[HW_MAXDEV];
static size_t lmem_size[HW_MAXDEV];

static CUresult a_LaunchKernel(CUhandle fh, unsigned gx, unsigned gy, unsigned gz, unsigned bx, unsigned by, unsigned bz, unsigned shared, CUhandle st, void **args,
                               void **extra)
{
    struct func *f = (struct func *)fh;
    struct module *m = f->m;
    struct pg_kernel *k = &m->p.k[f->k];
    int d = m->dev, slot, i;
    unsigned char *a;
    unsigned h = k->hidden, u[8];
    unsigned long long q, threads = (unsigned long long)gx * gy * gz * bx * by * bz;
    struct amd_dispatch D0;
    long long id;
    static int trace = -1;
    (void)st;
    if (trace < 0)
        trace = getenv("MCUDA_AMD_TRACE") && getenv("MCUDA_AMD_TRACE")[0] == '1';
    if (trace) /* (each launch, with MCUDA_AMD_SYNC=1 the one that hangs is the last) */
        fprintf(stderr, "amd: launch %s grid %u %u %u block %u %u %u shared %u\n", k->name, gx, gy, gz, bx, by, bz, shared);
    if (!gx || !gy || !gz || !bx || !by || !bz)
        return 1;
    if ((unsigned long long)bx * by * bz > 1024 || k->lds + shared > 65536)
        return 1; /* CUDA_ERROR_INVALID_VALUE */
    if (gcn_vbudget(&tgt[d], bx * by * bz) < k->nvgpr)
        return 701; /* CUDA_ERROR_LAUNCH_OUT_OF_RESOURCES: its waves would not all be resident (the GPU would hang at a barrier) */
    if (h + PG_H_SIZE > KA_SIZE)
        return 1;
    pthread_mutex_lock(&lock);
    if (!ka[d]) {
        ka[d] = (unsigned char *)amd_alloc(&devs[d], (size_t)KA_SLOTS * KA_SIZE, AMD_MEM_HOST);
        if (!ka[d]) {
            pthread_mutex_unlock(&lock);
            return 2;
        }
        for (i = 0; i < KA_SLOTS; i++)
            ka_id[d][i] = -1;
    }
    slot = ka_next[d]++ % KA_SLOTS;
    if (ka_id[d][slot] >= 0 && amd_wait(&devs[d], ka_id[d][slot]) < 0) {
        pthread_mutex_unlock(&lock);
        return 999;
    }
    /* local memory: frame bytes for every thread of the grid */
    if (k->frame && threads * k->frame + 4096 > lmem_size[d]) {
        if (last[d] >= 0)
            amd_wait(&devs[d], last[d]);
        if (lmem[d])
            amd_free(&devs[d], lmem[d]);
        lmem_size[d] = (size_t)(threads * k->frame) + 4096;
        lmem[d] = amd_alloc(&devs[d], lmem_size[d], memkind());
        if (!lmem[d]) {
            lmem_size[d] = 0;
            pthread_mutex_unlock(&lock);
            return 2;
        }
    }
    if (!pfbuf[d]) {
        pfbuf[d] = (unsigned *)amd_alloc(&devs[d], PF_SIZE, AMD_MEM_HOST);
        if (pfbuf[d]) {
            memset(pfbuf[d], 0, PF_SIZE);
            pfbuf[d][1] = PF_SIZE - 16;
        }
    }
    a = ka[d] + (size_t)slot * KA_SIZE;
    memset(a, 0, h + PG_H_SIZE);
    if (extra) {
        /* CU_LAUNCH_PARAM_BUFFER_POINTER (1), CU_LAUNCH_PARAM_BUFFER_SIZE (2), END (0) */
        void *buf = 0;
        size_t n = 0;
        for (i = 0; extra[i]; i += 2) {
            if ((size_t)extra[i] == 1)
                buf = extra[i + 1];
            else if ((size_t)extra[i] == 2)
                n = *(size_t *)extra[i + 1];
        }
        if (buf)
            memcpy(a, buf, n < k->kernarg ? n : k->kernarg);
    } else
        for (i = 0; i < k->nparam; i++)
            memcpy(a + k->poff[i], args[i], k->psize[i]);
    u[0] = bx, u[1] = by, u[2] = bz, u[3] = gx, u[4] = gy, u[5] = gz, u[6] = k->frame, u[7] = k->lds;
    memcpy(a + h + PG_H_NTID, u, 32);
    q = (unsigned long long)(size_t)lmem[d];
    memcpy(a + h + PG_H_LOCAL, &q, 8);
    q = (unsigned long long)(size_t)m->gtab;
    memcpy(a + h + PG_H_GTAB, &q, 8);
    q = (unsigned long long)(size_t)pfbuf[d];
    memcpy(a + h + PG_H_PRINTF, &q, 8);
    memset(&D0, 0, sizeof D0);
    D0.kd = m->code[f->k];
    D0.kernarg = a;
    D0.grid[0] = gx, D0.grid[1] = gy, D0.grid[2] = gz;
    D0.block[0] = bx, D0.block[1] = by, D0.block[2] = bz;
    D0.lds = k->lds + shared;
    id = amd_submit(&devs[d], &D0);
    if (id < 0) {
        pthread_mutex_unlock(&lock);
        return 999;
    }
    ka_id[d][slot] = id;
    last[d] = id;
    amd_dispatch_names[id & 1023] = k->name;
    {   /* (what it was given, for a fault's report: kfd.c) */
        const unsigned nb = k->kernarg < sizeof amd_dispatch_args[0] ? (unsigned)k->kernarg : (unsigned)sizeof amd_dispatch_args[0];
        memset(amd_dispatch_args[id & 1023], 0, sizeof amd_dispatch_args[0]);
        memcpy(amd_dispatch_args[id & 1023], a, nb);
        amd_dispatch_ka[id & 1023] = a, amd_dispatch_nka[id & 1023] = nb;
        amd_dispatch_grid[id & 1023][0] = gx, amd_dispatch_grid[id & 1023][1] = bx;
    }
    if (trace)
        fprintf(stderr, "amd: dispatch %lld is %s\n", id, k->name);
    pthread_mutex_unlock(&lock);
    {
        static int sync = -1;
        if (sync < 0) {
            const char *e = getenv("MCUDA_AMD_SYNC");
            sync = e && e[0] == '1';
        }
        if (sync)
            return drain_dev(d);
    }
    return 0;
}
static CUresult a_FuncSetAttribute(CUhandle fh, int a, int v)
{
    struct func *f = (struct func *)fh;
    if (a == 8) {
        if (v < 0 || f->m->p.k[f->k].lds + (unsigned)v > 65536)
            return 1;
        f->maxdyn = v;
    }
    return 0;
}
static CUresult a_FuncGetAttribute(int *v, int a, CUhandle fh)
{
    struct func *f = (struct func *)fh;
    struct pg_kernel *k = &f->m->p.k[f->k];
    switch (a) {
    case 0: *v = k->maxntid ? (int)k->maxntid : 1024; break; /* MAX_THREADS_PER_BLOCK */
    case 1: *v = (int)k->lds; break;                         /* SHARED_SIZE_BYTES */
    case 2: *v = 0; break;                                    /* CONST_SIZE_BYTES */
    case 3: *v = (int)k->frame; break;                       /* LOCAL_SIZE_BYTES */
    case 4: *v = k->nvgpr; break;                            /* NUM_REGS */
    case 5: *v = 86; break;                                   /* PTX_VERSION */
    case 6: *v = 86; break;                                   /* BINARY_VERSION */
    case 8: *v = f->maxdyn; break;
    default: *v = 0;
    }
    return 0;
}
static CUresult a_Occupancy(int *n, CUhandle f, int bs, size_t dyn, unsigned fl)
{
    struct func *x = (struct func *)f;
    int w = (bs + 31) / 32, byw, bylds = 32;
    unsigned lds = x->m->p.k[x->k].lds + (unsigned)dyn;
    (void)fl;
    byw = w ? 64 / w : 1; /* (waves a CU holds, as RDNA2 has them: 2 SIMDs x 16 wave32 ... roughly) */
    if (lds)
        bylds = (int)(65536 / lds);
    *n = byw < bylds ? byw : bylds;
    if (*n < 1)
        *n = 1;
    return 0;
}

const char *hw_amd_why(void) { return why; }
/* the cache of compiled modules (mod.c) keeps this build's code apart: our compiler is the driver */
const char hw_amd_stamp[] = __DATE__ " " __TIME__;
int hw_amd_on;

/* fills hw with these; 0, or a cudaError_t number when there is no AMD GPU */
int hw_amd_open(void)
{
    hw_amd_on = 1;
#define A(m) hw.m = a_##m;
    A(Init) A(DriverGetVersion) A(DeviceGetCount) A(DeviceGet) A(DeviceGetName) A(DeviceGetUuid) A(DeviceTotalMem) A(DeviceGetAttribute)
    A(PrimaryCtxRetain) A(PrimaryCtxSetFlags) A(PrimaryCtxGetState) A(CtxSetCurrent) A(CtxEnablePeerAccess) A(CtxDisablePeerAccess)
    A(DeviceCanAccessPeer) A(DeviceGetP2PAttribute) A(CtxSynchronize) A(CtxGetStreamPriorityRange) A(ModuleLoadData) A(ModuleUnload)
    A(ModuleLoadDataEx) A(ModuleGetFunction) A(ModuleGetGlobal) A(LinkCreate) A(LinkAddData) A(LinkComplete) A(LinkDestroy) A(LaunchKernel)
    A(FuncSetAttribute) A(FuncGetAttribute) A(Occupancy) A(MemAlloc) A(MemFree) A(MemHostAlloc) A(MemFreeHost) A(MemAllocManaged) A(MemGetInfo)
    A(MemGetAddressRange) A(StreamIsCapturing) A(MemHostRegister) A(MemHostUnregister) A(MemHostGetDevicePointer) A(MemHostGetFlags)
    A(PointerGetAttribute) A(MemcpyHtoD) A(MemcpyDtoH) A(MemcpyDtoD) A(MemcpyHtoDAsync) A(MemcpyDtoHAsync) A(MemcpyDtoDAsync) A(MemcpyPeer)
    A(MemcpyPeerAsync) A(Memcpy2DUnaligned) A(Memcpy2DAsync) A(MemsetD8) A(MemsetD8Async) A(MemsetD2D8) A(MemsetD2D8Async)
    A(StreamCreateWithPriority) A(StreamGetPriority) A(StreamGetFlags) A(StreamDestroy) A(StreamSynchronize) A(StreamQuery) A(StreamWaitEvent)
    A(EventCreate) A(EventDestroy) A(EventRecordWithFlags) A(EventQuery) A(EventSynchronize) A(EventElapsedTime) A(StreamBeginCapture)
    A(StreamEndCapture) A(GraphInstantiate) A(GraphLaunch) A(GraphExecDestroy) A(GraphDestroy)
#undef A
    hw.lib = 0;
    return 0;
}

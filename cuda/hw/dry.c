/* mcudahw: MCUDA_DRY=1, a dry run - the program runs on the host as it would on the GPU and fills the caches (its
   kernels compiled to our own SASS, for this machine's GPU, into MCUDA_CACHE), but the GPU does no work and holds
   nothing: no context, no device memory, no launch. The driver is opened only to ask about the devices (name,
   attributes, memory: what the program plans from, and what the caches are keyed by); everything else is done here.

   Device memory is address space (mmap, never touched: copies to it do nothing, copies from it give zeros), streams,
   events, graphs and modules are handles, a launch does nothing, an event's elapsed time is 0. A kernel our code
   generator cannot make (one the driver's compiler would) is not made either: it is loaded as a handle and not cached.
   What a program computes is therefore zeros: a dry run is for its compiles - run it before the real run, outside
   the GPU's lock, then the real run under the lock finds every kernel made (nwc's scripts/gpurun.sh). */
#include "hw.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

int hw_dry_on;

static uintptr_t next_handle = 0x1000;
static CUhandle handle(void) { return (CUhandle)__sync_add_and_fetch(&next_handle, 16); }

/* memory: address space only (MAP_NORESERVE: a program's GBs cost nothing while nothing touches them) */
static CUresult d_alloc(CUdeviceptr *d, size_t n)
{
    void *p = mmap(0, n ? n : 1, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED)
        return 2; /* out of memory */
    *d = (CUdeviceptr)(uintptr_t)p;
    return 0;
}
static CUresult MemAlloc(CUdeviceptr *d, size_t n) { return d_alloc(d, n); }
static CUresult MemAllocManaged(CUdeviceptr *d, size_t n, unsigned f) { (void)f; return d_alloc(d, n); }
static CUresult MemFree(CUdeviceptr d) { (void)d; return 0; } /* (the size is not kept: address space, left mapped) */
static CUresult MemHostAlloc(void **p, size_t n, unsigned f) { (void)f; *p = calloc(1, n ? n : 1); return *p ? 0 : 2; }
static CUresult MemFreeHost(void *p) { free(p); return 0; }
static CUresult MemHostRegister(void *p, size_t n, unsigned f) { (void)p, (void)n, (void)f; return 0; }
static CUresult MemHostUnregister(void *p) { (void)p; return 0; }
static CUresult MemHostGetDevicePointer(CUdeviceptr *d, void *p, unsigned f) { (void)f; *d = (CUdeviceptr)(uintptr_t)p; return 0; }
static CUresult MemHostGetFlags(unsigned *f, void *p) { (void)p; *f = 0; return 0; }
static CUresult MemGetAddressRange(CUdeviceptr *b, size_t *n, CUdeviceptr d) { if (b) *b = d; if (n) *n = 0; return 0; }
static CUresult PointerGetAttribute(void *v, int a, CUdeviceptr d) { (void)v, (void)a, (void)d; return 1; } /* (ordinary host memory) */
static size_t dev_total;
static CUresult MemGetInfo(size_t *fr, size_t *tot) /* the whole GPU free, as the real run under its lock finds it */
{
    if (fr)
        *fr = dev_total - (dev_total >> 5);
    if (tot)
        *tot = dev_total;
    return 0;
}
/* copies: to the device nothing, from it zeros */
static CUresult MemcpyHtoD(CUdeviceptr d, const void *s, size_t n) { (void)d, (void)s, (void)n; return 0; }
static CUresult MemcpyDtoH(void *d, CUdeviceptr s, size_t n) { (void)s; memset(d, 0, n); return 0; }
static CUresult MemcpyDtoD(CUdeviceptr d, CUdeviceptr s, size_t n) { (void)d, (void)s, (void)n; return 0; }
static CUresult MemcpyHtoDAsync(CUdeviceptr d, const void *s, size_t n, CUhandle t) { (void)t; return MemcpyHtoD(d, s, n); }
static CUresult MemcpyDtoHAsync(void *d, CUdeviceptr s, size_t n, CUhandle t) { (void)t; return MemcpyDtoH(d, s, n); }
static CUresult MemcpyDtoDAsync(CUdeviceptr d, CUdeviceptr s, size_t n, CUhandle t) { (void)t; return MemcpyDtoD(d, s, n); }
static CUresult MemcpyPeer(CUdeviceptr d, CUhandle dc, CUdeviceptr s, CUhandle sc, size_t n) { (void)dc, (void)sc; return MemcpyDtoD(d, s, n); }
static CUresult MemcpyPeerAsync(CUdeviceptr d, CUhandle dc, CUdeviceptr s, CUhandle sc, size_t n, CUhandle t) { (void)t; return MemcpyPeer(d, dc, s, sc, n); }
static CUresult Memcpy2DUnaligned(const struct HwMemcpy2D *c)
{
    size_t y;
    if (c->dstMemoryType == 1 /* host */ && c->dstHost)
        for (y = 0; y < c->Height; y++)
            memset((char *)c->dstHost + (c->dstY + y) * c->dstPitch + c->dstXInBytes, 0, c->WidthInBytes);
    return 0;
}
static CUresult Memcpy2DAsync(const struct HwMemcpy2D *c, CUhandle t) { (void)t; return Memcpy2DUnaligned(c); }
static CUresult MemsetD8(CUdeviceptr d, unsigned char v, size_t n) { (void)d, (void)v, (void)n; return 0; }
static CUresult MemsetD8Async(CUdeviceptr d, unsigned char v, size_t n, CUhandle t) { (void)d, (void)v, (void)n, (void)t; return 0; }
static CUresult MemsetD2D8(CUdeviceptr d, size_t p, unsigned char v, size_t w, size_t h) { (void)d, (void)p, (void)v, (void)w, (void)h; return 0; }
static CUresult MemsetD2D8Async(CUdeviceptr d, size_t p, unsigned char v, size_t w, size_t h, CUhandle t) { (void)t; return MemsetD2D8(d, p, v, w, h); }

/* contexts */
static CUresult PrimaryCtxRetain(CUhandle *c, CUdevice d) { (void)d; *c = handle(); return 0; }
static CUresult PrimaryCtxSetFlags(CUdevice d, unsigned f) { (void)d, (void)f; return 0; }
static CUresult PrimaryCtxGetState(CUdevice d, unsigned *f, int *a) { (void)d; if (f) *f = 0; if (a) *a = 1; return 0; }
static CUresult CtxSetCurrent(CUhandle c) { (void)c; return 0; }
static CUresult CtxEnablePeerAccess(CUhandle c, unsigned f) { (void)c, (void)f; return 0; }
static CUresult CtxDisablePeerAccess(CUhandle c) { (void)c; return 0; }
static CUresult DeviceCanAccessPeer(int *can, CUdevice a, CUdevice b) { (void)a, (void)b; *can = 0; return 0; }
static CUresult DeviceGetP2PAttribute(int *v, int a, CUdevice x, CUdevice y) { (void)a, (void)x, (void)y; *v = 0; return 0; }
static CUresult CtxSynchronize(void) { return 0; }
static CUresult CtxGetStreamPriorityRange(int *lo, int *hi) { if (lo) *lo = 0; if (hi) *hi = -1; return 0; }

/* modules: handles (the code is made and cached before the load: mod.c) */
static CUresult ModuleLoadData(CUhandle *m, const void *img) { (void)img; *m = handle(); return 0; }
static CUresult ModuleUnload(CUhandle m) { (void)m; return 0; }
static CUresult ModuleLoadDataEx(CUhandle *m, const void *img, unsigned n, int *o, void **v) { (void)n, (void)o, (void)v; return ModuleLoadData(m, img); }
static CUresult ModuleGetFunction(CUhandle *f, CUhandle m, const char *name) { (void)m, (void)name; *f = handle(); return 0; }
static CUresult ModuleGetGlobal(CUdeviceptr *d, size_t *n, CUhandle m, const char *name)
{
    (void)m, (void)name;
    if (n)
        *n = 8;
    return d ? d_alloc(d, 1 << 16) : 0;
}
static CUresult LinkCreate(unsigned n, int *o, void **v, CUhandle *l) { (void)n, (void)o, (void)v; *l = handle(); return 0; }
static CUresult LinkAddData(CUhandle l, int t, void *d, size_t n, const char *nm, unsigned k, int *o, void **v) { (void)l, (void)t, (void)d, (void)n, (void)nm, (void)k, (void)o, (void)v; return 0; }
static CUresult LinkComplete(CUhandle l, void **c, size_t *n) { (void)l, (void)c, (void)n; return 999; } /* (never reached: mod.c makes no driver-compiled kernel in a dry run) */
static CUresult LinkDestroy(CUhandle l) { (void)l; return 0; }
static CUresult LaunchKernel(CUhandle f, unsigned gx, unsigned gy, unsigned gz, unsigned bx, unsigned by, unsigned bz, unsigned sm, CUhandle s, void **a, void **x)
{
    (void)f, (void)gx, (void)gy, (void)gz, (void)bx, (void)by, (void)bz, (void)sm, (void)s, (void)a, (void)x;
    return 0;
}
static CUresult FuncSetAttribute(CUhandle f, int a, int v) { (void)f, (void)a, (void)v; return 0; }
static CUresult FuncGetAttribute(int *v, int a, CUhandle f)
{
    (void)f;
    switch (a) {
    case 0: /* MAX_THREADS_PER_BLOCK */
        *v = 1024;
        break;
    case 4: /* NUM_REGS */
        *v = 32;
        break;
    case 5: /* PTX_VERSION */
    case 6: /* BINARY_VERSION */
        *v = 120;
        break;
    default:
        *v = 0;
    }
    return 0;
}
static CUresult Occupancy(int *n, CUhandle f, int b, size_t sm, unsigned fl) { (void)f, (void)b, (void)sm, (void)fl; *n = 1; return 0; }

/* streams, events, graphs (a stream's capture is kept: the run time asks whether it is capturing) */
#define NCAP 256
static CUhandle capturing[NCAP];
static CUresult StreamIsCapturing(CUhandle s, int *st)
{
    int i;
    *st = 0;
    for (i = 0; i < NCAP; i++)
        if (s && capturing[i] == s)
            *st = 1;
    return 0;
}
static CUresult StreamBeginCapture(CUhandle s, int mode)
{
    int i;
    (void)mode;
    for (i = 0; i < NCAP; i++)
        if (!capturing[i] && __sync_bool_compare_and_swap(&capturing[i], (CUhandle)0, s))
            return 0;
    return 0;
}
static CUresult StreamEndCapture(CUhandle s, CUhandle *g)
{
    int i;
    for (i = 0; i < NCAP; i++)
        if (s && capturing[i] == s)
            capturing[i] = 0;
    *g = handle();
    return 0;
}
static CUresult StreamCreateWithPriority(CUhandle *s, unsigned f, int p) { (void)f, (void)p; *s = handle(); return 0; }
static CUresult StreamGetPriority(CUhandle s, int *p) { (void)s; *p = 0; return 0; }
static CUresult StreamGetFlags(CUhandle s, unsigned *f) { (void)s; *f = 0; return 0; }
static CUresult StreamDestroy(CUhandle s) { (void)s; return 0; }
static CUresult StreamSynchronize(CUhandle s) { (void)s; return 0; }
static CUresult StreamQuery(CUhandle s) { (void)s; return 0; }
static CUresult StreamWaitEvent(CUhandle s, CUhandle e, unsigned f) { (void)s, (void)e, (void)f; return 0; }
static CUresult EventCreate(CUhandle *e, unsigned f) { (void)f; *e = handle(); return 0; }
static CUresult EventDestroy(CUhandle e) { (void)e; return 0; }
static CUresult EventRecordWithFlags(CUhandle e, CUhandle s, unsigned f) { (void)e, (void)s, (void)f; return 0; }
static CUresult EventQuery(CUhandle e) { (void)e; return 0; }
static CUresult EventSynchronize(CUhandle e) { (void)e; return 0; }
static CUresult EventElapsedTime(float *ms, CUhandle a, CUhandle b) { (void)a, (void)b; *ms = 0; return 0; }
static CUresult GraphInstantiate(CUhandle *x, CUhandle g, unsigned long long f) { (void)g, (void)f; *x = handle(); return 0; }
static CUresult GraphLaunch(CUhandle x, CUhandle s) { (void)x, (void)s; return 0; }
static CUresult GraphExecDestroy(CUhandle x) { (void)x; return 0; }
static CUresult GraphDestroy(CUhandle g) { (void)g; return 0; }

/* the driver's table, opened (Init and the device queries stay the driver's), made dry */
void hw_dry_fill(struct HwDriver *h)
{
#define DRY(m) h->m = m;
    DRY(MemAlloc) DRY(MemAllocManaged) DRY(MemFree) DRY(MemHostAlloc) DRY(MemFreeHost) DRY(MemHostRegister) DRY(MemHostUnregister)
    DRY(MemHostGetDevicePointer) DRY(MemHostGetFlags) DRY(MemGetAddressRange) DRY(PointerGetAttribute) DRY(MemGetInfo)
    DRY(MemcpyHtoD) DRY(MemcpyDtoH) DRY(MemcpyDtoD) DRY(MemcpyHtoDAsync) DRY(MemcpyDtoHAsync) DRY(MemcpyDtoDAsync) DRY(MemcpyPeer)
    DRY(MemcpyPeerAsync) DRY(Memcpy2DUnaligned) DRY(Memcpy2DAsync) DRY(MemsetD8) DRY(MemsetD8Async) DRY(MemsetD2D8) DRY(MemsetD2D8Async)
    DRY(PrimaryCtxRetain) DRY(PrimaryCtxSetFlags) DRY(PrimaryCtxGetState) DRY(CtxSetCurrent) DRY(CtxEnablePeerAccess)
    DRY(CtxDisablePeerAccess) DRY(DeviceCanAccessPeer) DRY(DeviceGetP2PAttribute) DRY(CtxSynchronize) DRY(CtxGetStreamPriorityRange)
    DRY(ModuleLoadData) DRY(ModuleUnload) DRY(ModuleLoadDataEx) DRY(ModuleGetFunction) DRY(ModuleGetGlobal) DRY(LinkCreate)
    DRY(LinkAddData) DRY(LinkComplete) DRY(LinkDestroy) DRY(LaunchKernel) DRY(FuncSetAttribute) DRY(FuncGetAttribute) DRY(Occupancy)
    DRY(StreamIsCapturing) DRY(StreamBeginCapture) DRY(StreamEndCapture) DRY(StreamCreateWithPriority) DRY(StreamGetPriority)
    DRY(StreamGetFlags) DRY(StreamDestroy) DRY(StreamSynchronize) DRY(StreamQuery) DRY(StreamWaitEvent) DRY(EventCreate)
    DRY(EventDestroy) DRY(EventRecordWithFlags) DRY(EventQuery) DRY(EventSynchronize) DRY(EventElapsedTime) DRY(GraphInstantiate)
    DRY(GraphLaunch) DRY(GraphExecDestroy) DRY(GraphDestroy)
#undef DRY
    hw_dry_on = 1;
    fprintf(stderr, "mcuda: a dry run (MCUDA_DRY): kernels compiled and cached, nothing done on the GPU\n");
}
/* the device's memory, for MemGetInfo (asked of the driver while it still answers: after Init, before the table is dry) */
void hw_dry_total(size_t t) { dev_total = t; }

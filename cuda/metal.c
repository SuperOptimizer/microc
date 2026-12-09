/* The GPU of a Mac as the place where kernels run: Metal, reached from C through the Objective-C run time, which
   is loaded when the program runs (dlopen: nothing of Apple's is needed to compile or link the library, as nothing
   of NVIDIA's is for cuda/hw). A kernel's decoded PTX is translated to the Metal Shading Language (msl.c), given
   to Metal's compiler once, and launched as a compute pass whose thread groups are the blocks.

   This is not a run time of its own beside the CPU's, as cuda/hw is: it is the CPU's with one more way to run a
   launch. Device memory is host memory in both, taken here from one arena that Metal sees as a buffer without a
   copy (the GPU of a Mac shares the machine's memory), so that a kernel which is not translated (msl.c says what
   is not) runs on the CPU over the same data, launch by launch, and says so once on standard error.
     MCUDA_BACKEND=cpu     Metal is not asked at all
     MCUDA_BACKEND=metal   a kernel that cannot run on the GPU is an error (719) instead of running on the CPU
     MCUDA_VERBOSE=1       says which it is, and each kernel as it is compiled
     MCUDA_METAL_ARENA=n   megabytes of the arena (default: the largest buffer the device allows)
     MCUDA_METAL_SRC=dir   the source of each kernel is written to dir/NAME.metal
     MCUDA_METAL_CHECK=0   accesses of device memory are not checked against the arena's bounds (faster; a kernel
                           that leaves the arena then reads and writes whatever is there, as on any GPU)
   Launches are queued (see the queue, below); streams and events stay bookkeeping, as on the CPU. */
#include "ptx.h"

#ifdef MC_METAL
#include <sys/mman.h>
#include <sys/time.h>

static double ms_now(void)
{
    struct timeval t;
    gettimeofday(&t, 0);
    return (double)t.tv_sec * 1e3 + (double)t.tv_usec * 1e-3;
}

char *mc_msl_kernel(McFunc *f, u64 shared_bytes, int check, char *why, u64 *frame, void ***vars, u8 ***copies, int *nvars); /* msl.c */
void *dlopen(const char *path, int mode);
void *dlsym(void *handle, const char *name);

typedef void *id;
typedef struct MSize {
    unsigned long w, h, d;
} MSize;

static void (*msg)(void); /* objc_msgSend */
static id (*sel_reg)(const char *);
static id (*get_class)(const char *);
static void *(*pool_push)(void);
static void (*pool_pop)(void *);

#define SEL(s) sel_reg(s)
#define M0(o, s) ((id (*)(id, id))msg)((id)(o), SEL(s))
#define M1(o, s, a) ((id (*)(id, id, id))msg)((id)(o), SEL(s), (id)(a))
#define L0(o, s) ((unsigned long (*)(id, id))msg)((id)(o), SEL(s))

static int state; /* 0: not asked yet, 1: Metal is there, 2: it is not (or is not wanted) */
static int strict, verbose;
static id dev, queue, heap, errbuf;
static u8 *arena;
static u64 arena_len;

/* ---- the arena: first fit, the free pieces in order of address ---- */

typedef struct Piece {
    u64 off, len;
} Piece;
static Piece *pieces;
static u64 npieces, cappieces;
#define HDR 32 /* before every block: its place and length in the arena */

static void *arena_alloc(u64 n, u64 align)
{
    u64 i;
    mcuda_lock(MC_LOCK_RT);
    for (i = 0; i < npieces; i++) {
        u64 at = (pieces[i].off + HDR + align - 1) & ~(align - 1), end = at + n, start = pieces[i].off;
        u64 *h;
        end = (end + 63) & ~(u64)63;
        if (end > pieces[i].off + pieces[i].len)
            continue;
        pieces[i].len -= end - start;
        pieces[i].off = end;
        if (!pieces[i].len) {
            memmove(pieces + i, pieces + i + 1, (npieces - i - 1) * sizeof *pieces);
            npieces--;
        }
        h = (u64 *)(arena + at - 16);
        h[0] = start;
        h[1] = end - start;
        mcuda_unlock(MC_LOCK_RT);
        return arena + at;
    }
    mcuda_unlock(MC_LOCK_RT);
    return 0;
}

static void arena_free(void *p)
{
    u64 *h = (u64 *)((u8 *)p - 16), off = h[0], len = h[1], lo = 0, hi;
    mcuda_lock(MC_LOCK_RT);
    hi = npieces;
    while (lo < hi) {
        u64 mid = (lo + hi) / 2;
        if (pieces[mid].off < off)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo > 0 && pieces[lo - 1].off + pieces[lo - 1].len == off) {
        pieces[lo - 1].len += len;
        if (lo < npieces && pieces[lo].off == off + len) {
            pieces[lo - 1].len += pieces[lo].len;
            memmove(pieces + lo, pieces + lo + 1, (npieces - lo - 1) * sizeof *pieces);
            npieces--;
        }
    } else if (lo < npieces && pieces[lo].off == off + len) {
        pieces[lo].off = off;
        pieces[lo].len += len;
    } else {
        if (npieces == cappieces) {
            u64 cap = cappieces * 2;
            Piece *q = (Piece *)realloc(pieces, cap * sizeof *q);
            if (!q) { /* (the block is lost to the arena; nothing else is wrong) */
                mcuda_unlock(MC_LOCK_RT);
                return;
            }
            pieces = q;
            cappieces = cap;
        }
        memmove(pieces + lo + 1, pieces + lo, (npieces - lo) * sizeof *pieces);
        pieces[lo].off = off;
        pieces[lo].len = len;
        npieces++;
    }
    mcuda_unlock(MC_LOCK_RT);
}

/* ---- Metal ---- */

static id nsstr(const char *s) { return ((id (*)(id, id, const char *))msg)(get_class("NSString"), SEL("stringWithUTF8String:"), s); }

static const char *errtext(id err)
{
    id d = err ? M0(err, "localizedDescription") : 0;
    return d ? ((const char *(*)(id, id))msg)(d, SEL("UTF8String")) : "?";
}

static void init(void)
{
    double t0 = ms_now();
    const char *e = getenv("MCUDA_BACKEND"), *v = getenv("MCUDA_VERBOSE"), *a = getenv("MCUDA_METAL_ARENA");
    void *metal, *pool;
    id (*create)(void);
    u64 max;
    state = 2;
    verbose = v && v[0] && v[0] != '0';
    if (e && !strcmp(e, "cpu")) {
        if (verbose)
            fprintf(stderr, "mcuda: the CPU run time (MCUDA_BACKEND)\n");
        return;
    }
    strict = e && (!strcmp(e, "metal") || !strcmp(e, "gpu"));
    dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", 1);
    metal = dlopen("/System/Library/Frameworks/Metal.framework/Metal", 1);
    msg = (void (*)(void))dlsym((void *)-2L, "objc_msgSend");
    sel_reg = (id (*)(const char *))dlsym((void *)-2L, "sel_registerName");
    get_class = (id (*)(const char *))dlsym((void *)-2L, "objc_getClass");
    pool_push = (void *(*)(void))dlsym((void *)-2L, "objc_autoreleasePoolPush");
    pool_pop = (void (*)(void *))dlsym((void *)-2L, "objc_autoreleasePoolPop");
    create = metal ? (id (*)(void))dlsym(metal, "MTLCreateSystemDefaultDevice") : 0;
    if (!msg || !sel_reg || !get_class || !pool_push || !pool_pop || !create || !(dev = create())) {
        if (strict) {
            fprintf(stderr, "mcuda: Metal is not there (no framework or no device); MCUDA_BACKEND=metal, so this is the end\n");
            exit(1);
        }
        if (verbose)
            fprintf(stderr, "mcuda: the CPU run time (Metal has no device)\n");
        return;
    }
    pool = pool_push();
    queue = M0(dev, "newCommandQueue");
    max = L0(dev, "maxBufferLength");
    arena_len = a && atol(a) > 0 ? (u64)atol(a) << 20 : max;
    if (arena_len > max)
        arena_len = max;
    arena_len &= ~(u64)16383;
    arena = (u8 *)mmap(0, arena_len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (arena == (u8 *)MAP_FAILED)
        arena = 0;
    if (arena)
        heap = ((id (*)(id, id, void *, unsigned long, unsigned long, id))msg)(dev, SEL("newBufferWithBytesNoCopy:length:options:deallocator:"), arena, arena_len, 0UL, (id)0);
    errbuf = ((id (*)(id, id, unsigned long, unsigned long))msg)(dev, SEL("newBufferWithLength:options:"), 16UL, 0UL);
    pieces = (Piece *)malloc(64 * sizeof *pieces);
    if (!queue || !heap || !errbuf || !pieces) {
        if (strict) {
            fprintf(stderr, "mcuda: Metal gives no arena of %lu MB; MCUDA_BACKEND=metal, so this is the end\n", arena_len >> 20);
            exit(1);
        }
        fprintf(stderr, "mcuda: Metal gives no arena of %lu MB; the CPU run time is used instead\n", arena_len >> 20);
        arena = 0;
        pool_pop(pool);
        return;
    }
    cappieces = 64;
    npieces = 1;
    pieces[0].off = 0;
    pieces[0].len = arena_len;
    state = 1;
    if (verbose) {
        id name = M0(dev, "name");
        fprintf(stderr, "mcuda: Metal (%s), an arena of %lu MB, ready after %d ms\n", name ? ((const char *(*)(id, id))msg)(name, SEL("UTF8String")) : "?", arena_len >> 20,
                (int)(ms_now() - t0));
    }
    pool_pop(pool);
}

static int on(void)
{
    if (!state) {
        mcuda_lock(MC_LOCK_RT);
        if (!state)
            init();
        mcuda_unlock(MC_LOCK_RT);
    }
    return state == 1;
}

int mc_metal_inarena(const void *p) { return arena && (u64)((const u8 *)p - arena) < arena_len; }

/* Device memory: from the arena when Metal is there (0: it is full), from malloc when not. */
void *mc_dev_malloc(u64 n)
{
    if (on())
        return arena_alloc(n, 64);
    return malloc(n);
}

void mc_dev_free(void *p)
{
    if (mc_metal_inarena(p))
        arena_free(p);
    else
        free(p);
}

/* ---- a launch's arguments that are blocks of memory (rt.c, __mcuda_block) ---- */

#define STAGE_BYTES ((u64)1 << 20)
static u8 *stage, *big[64];
static u64 stage_used;
static int nbig;

void *mc_metal_block(void *p, u64 n)
{
    u8 *q = 0;
    u64 len = n;
    if (!on())
        return p;
    if (!stage)
        stage = (u8 *)arena_alloc(STAGE_BYTES, 64);
    n = (n + 63) & ~(u64)63;
    if (stage && stage_used + n <= STAGE_BYTES) {
        q = stage + stage_used;
        stage_used += n;
    } else if (nbig < 64 && (q = (u8 *)arena_alloc(n, 64)) != 0)
        big[nbig++] = q;
    if (!q)
        return p; /* (no room: the kernel then runs into the bad address, and the launch says so) */
    memcpy(q, p, len);
    return q;
}

/* the launch they were made for is over, or queued: then they last until it has run */
void mc_metal_blocks_done(void)
{
    if (!stage_used && !nbig)
        return;
    if (mc_metal_pending) {
        if (stage_used < STAGE_BYTES / 2 && nbig < 32)
            return;
        mc_metal_sync(0);
    }
    stage_used = 0;
    while (nbig)
        arena_free(big[--nbig]);
}

/* ---- kernels ---- */

/* The copy in the arena of a variable that lies in host memory (0: no room). One per variable, for good. */
typedef struct Shadow {
    u8 *addr, *copy;
    struct Shadow *next;
} Shadow;
static Shadow *shadows;

u8 *mc_metal_shadow(u8 *addr, u64 size)
{
    Shadow *s;
    for (s = shadows; s; s = s->next)
        if (s->addr == addr)
            return s->copy;
    s = (Shadow *)malloc(sizeof *s);
    if (!s)
        return 0;
    s->addr = addr;
    s->copy = (u8 *)arena_alloc(size ? size : 1, 64);
    if (!s->copy) {
        free(s);
        return 0;
    }
    s->next = shadows;
    shadows = s;
    return s->copy;
}

typedef struct Pipe {
    McFunc *f;
    u64 shared;
    id pso; /* 0: not translated, or Metal's compiler refused it */
    u64 maxthr;
    Gvar **vars; /* the variables in host memory it names, and their copies in the arena */
    u8 **copies;
    int nvars;
    struct Pipe *next;
} Pipe;
static Pipe *pipes;

static Pipe *pipe_get(McFunc *f, u64 shared)
{
    Pipe *p;
    char why[240], path[600];
    char *src;
    const char *dir;
    id opts, lib, fn, err = 0;
    u64 frame = 0;
    double t0 = ms_now();
    for (p = pipes; p; p = p->next)
        if (p->f == f && p->shared == shared)
            return p;
    p = (Pipe *)calloc(1, sizeof *p);
    if (!p)
        return 0;
    p->f = f;
    p->shared = shared;
    p->next = pipes;
    pipes = p;
    why[0] = 0;
    src = mc_msl_kernel(f, shared, !(getenv("MCUDA_METAL_CHECK") && getenv("MCUDA_METAL_CHECK")[0] == '0'), why, &frame, (void ***)&p->vars, &p->copies,
                        &p->nvars);
    if (!src) {
        fprintf(stderr, "mcuda: %s runs on the CPU, not on the GPU: %s\n", f->name, why);
        return p;
    }
    dir = getenv("MCUDA_METAL_SRC");
    if (dir && strlen(dir) + strlen(f->name) < sizeof path - 16) {
        FILE *o;
        sprintf(path, "%s/%s.metal", dir, f->name);
        o = fopen(path, "w");
        if (o) {
            fputs(src, o);
            fclose(o);
        }
    }
    opts = M0(M0(get_class("MTLCompileOptions"), "alloc"), "init");
    ((void (*)(id, id, int))msg)(opts, SEL("setFastMathEnabled:"), 0);
    lib = ((id (*)(id, id, id, id, id *))msg)(dev, SEL("newLibraryWithSource:options:error:"), nsstr(src), opts, &err);
    free(src);
    if (!lib) {
        fprintf(stderr, "mcuda: %s runs on the CPU, not on the GPU: Metal's compiler refuses its translation: %s\n", f->name, errtext(err));
        return p;
    }
    fn = M1(lib, "newFunctionWithName:", nsstr("mc_kernel"));
    err = 0;
    p->pso = fn ? ((id (*)(id, id, id, id *))msg)(dev, SEL("newComputePipelineStateWithFunction:error:"), fn, &err) : 0;
    if (!p->pso) {
        fprintf(stderr, "mcuda: %s runs on the CPU, not on the GPU: Metal makes no pipeline of it: %s\n", f->name, errtext(err));
        return p;
    }
    p->maxthr = L0(p->pso, "maxTotalThreadsPerThreadgroup");
    if (verbose)
        fprintf(stderr, "mcuda: %s is compiled for Metal in %d ms (shared memory %lu, frame memory %lu, at most %lu threads in a block)\n", f->name,
                (int)(ms_now() - t0), shared, frame, p->maxthr);
    return p;
}

/* Run the launch on the GPU. 1 if that was done (or tried), with the launch's result in *rc; 0 if the CPU is to
   run it. f is decoded. */
/* ---- the queue ----
   A launch is handed to the GPU and not waited for: the next can be prepared while it runs, and the wait (most of
   what a small launch costs) is paid once for many. What is queued has run before the host looks: before any
   function of the run time that reads or frees device memory or asks for the error (lock.c, mcuda_lock), before a
   kernel runs on the CPU, and in cudaDeviceSynchronize and cudaStreamSynchronize, which return the error of a kernel
   that failed, as on any GPU. Not queued: a kernel with shadows of the host's objects, and every launch while
   managed memory is allocated, which the host reads without a call. MCUDA_METAL_ASYNC=0: none is, =1: also then. */
int mc_metal_pending, mc_metal_hold;
static void later_flush(void);
static id last_cb;
static int async_mode = -1, async_err;
static char last_name[204];

static int finish(id cb, const char *name)
{
    static const char *const what[5] = {"", "a memory access at a bad address", "a trap or a call of an undefined function",
                                        "brx.idx with an index outside its list", "an assertion failed"};
    long st;
    u32 fault;
    char m[500];
    M0(cb, "waitUntilCompleted");
    st = (long)L0(cb, "status");
    fault = *(u32 *)M0(errbuf, "contents");
    memset(M0(errbuf, "contents"), 0, 16);
    if (st == 4 && !fault)
        return 0;
    if (st != 4)
        sprintf(m, "mcuda: %.200s: Metal did not complete the launch: %.200s", name, errtext(M0(cb, "error")));
    else
        sprintf(m, "mcuda: %.200s: %s (on the GPU: MCUDA_BACKEND=cpu runs it on the CPU, which says where)", name, what[fault < 5 ? fault : 0]);
    fprintf(stderr, "%s\n", m);
    mc_set_error(m);
    return 719;
}

/* What is queued has run when this returns. The error of a kernel that failed is recorded as the last error; take:
   it is also returned (once). */
int mc_metal_sync(int take)
{
    int e;
    if (mc_metal_pending) {
        void *pool = pool_push();
        id cb = last_cb;
        mc_metal_pending = 0;
        last_cb = 0;
        e = finish(cb, last_name);
        M0(cb, "release");
        pool_pop(pool);
        if (e) {
            async_err = e;
            mcuda_async_error(e);
        }
    }
    later_flush();
    e = async_err;
    if (take)
        async_err = 0;
    return take ? e : 0;
}

int mc_metal_launch(McFunc *f, const u32 grid[3], const u32 block[3], u64 dyn_shared, const void *params, int *rc)
{
    struct {
        u64 base, len;
        u32 grid[3], block[3], dynsh, totsh;
    } u;
    static const u8 nothing[16];
    Pipe *p;
    void *pool;
    id cb, en;
    MSize g, b;
    u64 shared = f->mod->shared_static + dyn_shared, nthr = (u64)block[0] * block[1] * block[2];
    int i, queued;
    const char *why = 0;
    if (!on())
        return 0;
    if (async_mode < 0) {
        const char *e = getenv("MCUDA_METAL_ASYNC");
        async_mode = e && e[0] == '0' ? 0 : e && e[0] == '1' ? 2 : 1;
    }
    pool = pool_push();
    mcuda_lock(MC_LOCK_MODULE);
    if (shared > L0(dev, "maxThreadgroupMemoryLength"))
        why = "a block's shared memory is more than Metal allows a thread group";
    else if (f->param_bytes > 4096)
        why = "more than 4096 bytes of parameters";
    p = why ? 0 : pipe_get(f, shared);
    mcuda_unlock(MC_LOCK_MODULE);
    if (!why && (!p || !p->pso))
        why = "";
    else if (!why && nthr > p->maxthr)
        why = "more threads in a block than Metal allows this kernel";
    if (why) {
        static McFunc *said;
        if (why[0] && said != f) {
            fprintf(stderr, "mcuda: %s runs on the CPU, not on the GPU: %s\n", f->name, why);
            said = f;
        }
        pool_pop(pool);
        mc_metal_sync(0); /* (it runs on the CPU, after what is queued) */
        if (strict) {
            char m[300];
            sprintf(m, "mcuda: %.200s cannot run on the GPU and MCUDA_BACKEND=metal", f->name);
            mc_set_error(m);
            fprintf(stderr, "%s\n", m);
            *rc = 719;
            return 1;
        }
        return 0;
    }
    u.base = (u64)arena;
    u.len = arena_len;
    u.grid[0] = grid[0], u.grid[1] = grid[1], u.grid[2] = grid[2];
    u.block[0] = block[0], u.block[1] = block[1], u.block[2] = block[2];
    u.dynsh = (u32)dyn_shared;
    u.totsh = (u32)shared;
    g.w = grid[0], g.h = grid[1], g.d = grid[2];
    b.w = block[0], b.h = block[1], b.d = block[2];
    mcuda_lock(MC_LOCK_JOB);
    for (i = 0; i < p->nvars; i++)
        memcpy(p->copies[i], p->vars[i]->addr, p->vars[i]->size);
    queued = async_mode && !p->nvars && (async_mode == 2 || !mc_managed_live);
    if (!queued)
        mc_metal_sync(0);
    cb = M0(queue, "commandBuffer");
    en = M0(cb, "computeCommandEncoder");
    M1(en, "setComputePipelineState:", p->pso);
    ((void (*)(id, id, id, unsigned long, unsigned long))msg)(en, SEL("setBuffer:offset:atIndex:"), heap, 0UL, 0UL);
    ((void (*)(id, id, const void *, unsigned long, unsigned long))msg)(en, SEL("setBytes:length:atIndex:"), f->param_bytes ? params : (const void *)nothing,
                                                                        f->param_bytes ? (unsigned long)((f->param_bytes + 15) & ~(u64)15) : 16UL, 1UL);
    ((void (*)(id, id, const void *, unsigned long, unsigned long))msg)(en, SEL("setBytes:length:atIndex:"), &u, (unsigned long)sizeof u, 2UL);
    ((void (*)(id, id, id, unsigned long, unsigned long))msg)(en, SEL("setBuffer:offset:atIndex:"), errbuf, 0UL, 3UL);
    ((void (*)(id, id, MSize, MSize))msg)(en, SEL("dispatchThreadgroups:threadsPerThreadgroup:"), g, b);
    M0(en, "endEncoding");
    M0(cb, "commit");
    *rc = 0;
    if (queued) {
        if (last_cb)
            M0(last_cb, "release"); /* (the queue runs them in order: the last is waited for) */
        last_cb = M0(cb, "retain");
        mc_metal_pending = 1;
        sprintf(last_name, "%.200s", f->name);
        mcuda_unlock(MC_LOCK_JOB);
    } else {
        *rc = finish(cb, f->name);
        for (i = 0; i < p->nvars; i++)
            if (p->vars[i]->space != SP_CONST && memcmp(p->vars[i]->addr, p->copies[i], p->vars[i]->size)) /* (what the kernel
                did not write may be an object of the program that cannot be written) */
                memcpy(p->vars[i]->addr, p->copies[i], p->vars[i]->size);
        mcuda_unlock(MC_LOCK_JOB);
    }
    pool_pop(pool);
    return 1;
}

/* ---- matrix products (cublaslt.c): Apple's libraries ----
   cublasLtMatmul's sums are the expensive part, and a Mac has two libraries that make them much faster than the loop
   of cublaslt.c: Accelerate's sgemm on the CPU (its matrix coprocessor) and Metal Performance Shaders on the GPU.
   Neither adds in the order cublasLt.h promises (four partial sums), so the results differ from the CPU run time's in
   the last bits.
     MCUDA_BLAS=exact        the loop of cublaslt.c, bit for bit as cublasLt.h says (MCUDA_BACKEND=cpu means this too)
     MCUDA_BLAS=accelerate   Accelerate always
     MCUDA_BLAS=mps          Metal Performance Shaders where it applies (below), Accelerate otherwise
   The default is the GPU (below) for the products MCUDA_MPS_MIN (default 2^22) or more multiplications large whose
   matrices are floats and halves in device memory, and Accelerate for the rest.
   The Neural Engine is no third: it runs whole networks that Core ML has compiled for it, not a product or a kernel. */
static int blas_state; /* 0: not asked, 1: exact, 2: accelerate, 3: mps where it applies, else accelerate */
static void (*sgemm)(int, int, int, int, int, int, float, const float *, int, const float *, int, float, float *, int);
static int mps_ok;
static u64 mps_min = (u64)1 << 22;

static int blas(void)
{
    if (!blas_state) {
        const char *e = getenv("MCUDA_BLAS"), *b = getenv("MCUDA_BACKEND"), *mn = getenv("MCUDA_MPS_MIN");
        void *acc;
        int want = e && !strcmp(e, "exact") ? 1 : e && !strcmp(e, "mps") ? 3 : 2;
        if (b && !strcmp(b, "cpu") && !e)
            want = 1;
        if (mn)
            mps_min = (u64)atol(mn);
        if (want > 1) {
            acc = dlopen("/System/Library/Frameworks/Accelerate.framework/Accelerate", 1);
            sgemm = acc ? (void (*)(int, int, int, int, int, int, float, const float *, int, const float *, int, float, float *, int))dlsym(acc, "cblas_sgemm") : 0;
            if (!sgemm)
                want = 1;
        }
        if (want > 1 && on() && dlopen("/System/Library/Frameworks/MetalPerformanceShaders.framework/MetalPerformanceShaders", 1) &&
            get_class("MPSMatrixMultiplication"))
            mps_ok = 1;
        if (want == 2 && e)
            mps_ok = 0; /* (asked for by name) */
        if (want == 3 && mps_ok)
            mps_min = 0;
        blas_state = want;
        if (verbose || (getenv("MCUDA_VERBOSE") && getenv("MCUDA_VERBOSE")[0] != '0'))
            fprintf(stderr, "mcuda: cublasLtMatmul: %s\n", want == 1 ? "the run time's own sums" : mps_ok ? "Accelerate, and Metal Performance Shaders for large products" : "Accelerate");
    }
    return blas_state;
}

/* P (m x n, by rows) = A (m x k, by rows) times the transpose of B (n x k, by rows). 0 if it is not done here. */
int mc_apple_sgemm(u64 m, u64 n, u64 k, const float *a, const float *b, float *p)
{
    if (blas() < 2 || m > 0x7fffffff || n > 0x7fffffff || k > 0x7fffffff)
        return 0;
    mc_metal_sync(0);
    sgemm(101, 111, 112, (int)m, (int)n, (int)k, 1.0f, a, (int)k, b, (int)k, 0.0f, p, (int)n);
    return 1;
}

/* ---- cublasLtMatmul on the GPU ----
   D = epilogue(alpha * op(A) * op(B) + beta * C) for a batch of column-major matrices of floats and halves in the
   arena, all of it queued on the GPU like a launch: Metal Performance Shaders multiplies (halves too, with float
   sums: measured), and unless the product can be written to D as it is (no bias, no ReLU, C is D or not read) it goes
   to floats in the arena, from which a kernel of ours adds beta * C and the bias, cuts at 0 and writes D in its type.
   Another kernel of ours first copies what MPS does not take as it lies (see below). A half result is rounded once. A
   column-major matrix is the row-major one of its transpose: MPS is given D' = op(B)' * op(A)'. */
static const char gemm_src[] =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "typedef half __attribute__((may_alias)) A_half;\n"
    "typedef float __attribute__((may_alias)) A_float;\n"
    "struct CV { ulong src, dst, sstride; uint rows, cols, ld, hlf; };\n"
    "kernel void mc_conv(device uchar *H [[buffer(0)]], constant CV &u [[buffer(1)]], uint3 g [[thread_position_in_grid]])\n"
    "{\n"
    "    ulong e = (ulong)g.y * u.ld + g.x;\n"
    "    device uchar *s = H + u.src + (ulong)g.z * u.sstride;\n"
    "    float v = u.hlf != 0u ? (float)*(device A_half *)(s + e * 2ul) : *(device A_float *)(s + e * 4ul);\n"
    "    *(device A_float *)(H + u.dst + (((ulong)g.z * u.cols + g.y) * u.rows + g.x) * 4ul) = v;\n"
    "}\n"
    "struct EP { ulong t, c, d, bias, cstride, dstride; uint m, n, ldc, ldd, dhalf, bhalf, flags; float beta; };\n"
    "kernel void mc_epi(device uchar *H [[buffer(0)]], constant EP &u [[buffer(1)]], uint3 g [[thread_position_in_grid]])\n"
    "{\n"
    "    float v = *(device A_float *)(H + u.t + (((ulong)g.z * u.n + g.y) * u.m + g.x) * 4ul);\n"
    "    if ((u.flags & 1u) != 0u) {\n"
    "        device uchar *c = H + u.c + (ulong)g.z * u.cstride;\n"
    "        ulong e = (ulong)g.y * u.ldc + g.x;\n"
    "        float cv = u.dhalf != 0u ? (float)*(device A_half *)(c + e * 2ul) : *(device A_float *)(c + e * 4ul);\n"
    "        v += u.beta * cv;\n"
    "    }\n"
    "    if ((u.flags & 2u) != 0u)\n"
    "        v += u.bhalf != 0u ? (float)*(device A_half *)(H + u.bias + (ulong)g.x * 2ul) : *(device A_float *)(H + u.bias + (ulong)g.x * 4ul);\n"
    "    if ((u.flags & 4u) != 0u && v < 0.0f)\n"
    "        v = 0.0f;\n"
    "    device uchar *d = H + u.d + (ulong)g.z * u.dstride;\n"
    "    ulong e = (ulong)g.y * u.ldd + g.x;\n"
    "    if (u.dhalf != 0u)\n"
    "        *(device A_half *)(d + e * 2ul) = (half)v;\n"
    "    else\n"
    "        *(device A_float *)(d + e * 4ul) = v;\n"
    "}\n";
static id conv_pso, epi_pso;
static int gemm_state; /* 0: not compiled, 1: there, 2: not to be had */

static int gemm_kernels(void)
{
    if (!gemm_state) {
        id opts, lib, fn, err = 0;
        gemm_state = 2;
        opts = M0(M0(get_class("MTLCompileOptions"), "alloc"), "init");
        ((void (*)(id, id, int))msg)(opts, SEL("setFastMathEnabled:"), 0);
        lib = ((id (*)(id, id, id, id, id *))msg)(dev, SEL("newLibraryWithSource:options:error:"), nsstr(gemm_src), opts, &err);
        if (lib) {
            fn = M1(lib, "newFunctionWithName:", nsstr("mc_conv"));
            conv_pso = fn ? ((id (*)(id, id, id, id *))msg)(dev, SEL("newComputePipelineStateWithFunction:error:"), fn, &err) : 0;
            fn = M1(lib, "newFunctionWithName:", nsstr("mc_epi"));
            epi_pso = fn ? ((id (*)(id, id, id, id *))msg)(dev, SEL("newComputePipelineStateWithFunction:error:"), fn, &err) : 0;
        }
        if (conv_pso && epi_pso)
            gemm_state = 1;
        else
            fprintf(stderr, "mcuda: cublasLtMatmul is not computed on the GPU: Metal refuses its kernels: %s\n", errtext(err));
    }
    return gemm_state == 1;
}

/* one thread an element: x by y by z of them */
static void gemm_run(id cb, id pso, const void *u, unsigned long ulen, u64 x, u64 y, u64 z)
{
    MSize n, tg;
    id en = M0(cb, "computeCommandEncoder");
    n.w = x, n.h = y, n.d = z;
    tg.w = L0(pso, "threadExecutionWidth");
    tg.h = L0(pso, "maxTotalThreadsPerThreadgroup") / tg.w;
    tg.d = 1;
    M1(en, "setComputePipelineState:", pso);
    ((void (*)(id, id, id, unsigned long, unsigned long))msg)(en, SEL("setBuffer:offset:atIndex:"), heap, 0UL, 0UL);
    ((void (*)(id, id, const void *, unsigned long, unsigned long))msg)(en, SEL("setBytes:length:atIndex:"), u, ulen, 1UL);
    ((void (*)(id, id, MSize, MSize))msg)(en, SEL("dispatchThreads:threadsPerThreadgroup:"), n, tg);
    M0(en, "endEncoding");
}

/* what is to be freed and released once the queue has run */
#define NLATER 192
static void *later_mem[NLATER];
static id later_obj[NLATER];
static int nlater_mem, nlater_obj;

static void later_flush(void)
{
    while (nlater_obj)
        M0(later_obj[--nlater_obj], "release");
    while (nlater_mem)
        arena_free(later_mem[--nlater_mem]);
}

static id mps_matrix(const void *p, u64 rows, u64 cols, u64 batch, u64 row_bytes, u64 matrix_bytes, int half)
{
    id d = ((id (*)(id, id, unsigned long, unsigned long, unsigned long, unsigned long, unsigned long, unsigned))msg)(
        get_class("MPSMatrixDescriptor"), SEL("matrixDescriptorWithRows:columns:matrices:rowBytes:matrixBytes:dataType:"), (unsigned long)rows,
        (unsigned long)cols, (unsigned long)batch, (unsigned long)row_bytes, (unsigned long)matrix_bytes, half ? 0x10000010U : 0x10000020U);
    id m = d ? ((id (*)(id, id, id, unsigned long, id))msg)(M0(get_class("MPSMatrix"), "alloc"), SEL("initWithBuffer:offset:descriptor:"), heap,
                                                            (unsigned long)((const u8 *)p - arena), d)
             : 0;
    if (m)
        later_obj[nlater_obj++] = m;
    return m;
}

/* the multiplication of MPS for these shapes: making one costs as much as a small product, so the last ones are kept */
#define NKERN 64
static struct {
    int tl, tr;
    u64 rows, cols, inner;
    float alpha, beta;
    id k;
} kern[NKERN];
static int nkern, kern_next;

static id mps_kernel(int tl, int tr, u64 rows, u64 cols, u64 inner, float alpha, float beta)
{
    int i;
    id k;
    for (i = 0; i < nkern; i++)
        if (kern[i].tl == tl && kern[i].tr == tr && kern[i].rows == rows && kern[i].cols == cols && kern[i].inner == inner &&
            !memcmp(&kern[i].alpha, &alpha, sizeof alpha) && !memcmp(&kern[i].beta, &beta, sizeof beta))
            return kern[i].k;
    k = ((id (*)(id, id, id, int, int, unsigned long, unsigned long, unsigned long, double, double))msg)(
        M0(get_class("MPSMatrixMultiplication"), "alloc"),
        SEL("initWithDevice:transposeLeft:transposeRight:resultRows:resultColumns:interiorColumns:alpha:beta:"), dev, tl, tr, (unsigned long)rows,
        (unsigned long)cols, (unsigned long)inner, (double)alpha, (double)beta);
    if (!k)
        return 0;
    if (nkern < NKERN)
        i = nkern++;
    else {
        i = kern_next = (kern_next + 1) % NKERN;
        if (nlater_obj < NLATER)
            later_obj[nlater_obj++] = kern[i].k; /* (it may be in a product that is queued) */
    }
    kern[i].tl = tl, kern[i].tr = tr, kern[i].rows = rows, kern[i].cols = cols, kern[i].inner = inner, kern[i].alpha = alpha, kern[i].beta = beta;
    kern[i].k = k;
    return k;
}

/* 1: it is computed (or queued), 0: it is not for the GPU (the caller computes it), -1: it failed */
int mc_metal_gemm(const McGemm *q)
{
    u64 m = q->m, n = q->n, k = q->k, nb = (u64)q->batch, work;
    u64 ar = q->ta ? k : m, ac = q->ta ? m : k, br = q->tb ? n : k, bc = q->tb ? k : n;
    const u8 *A = (const u8 *)q->A, *B = (const u8 *)q->B, *T = 0;
    u8 *D = (u8 *)q->D, *t;
    u64 ea = q->ta_ ? 2 : 4, eb = q->tb_ ? 2 : 4, ed = q->td_ ? 2 : 4;
    u64 a_row = (u64)q->lda * ea, a_mat = (u64)q->sa * ea, b_row = (u64)q->ldb * eb, b_mat = (u64)q->sb * eb;
    int direct, queued, rc = 1, need_c = q->beta != 0, ha = q->ta_, hb = q->tb_;
    void *pool;
    id ma, mb, md, mm, cb;
    work = m * n * k * nb;
    if (blas() < 2 || !mps_ok || work < mps_min || q->ta_ > 1 || q->tb_ > 1 || q->td_ > 1 || (q->bias && q->tbias_ > 1))
        return 0;
    if (!mc_metal_inarena(A) || !mc_metal_inarena(B) || !mc_metal_inarena(D) || (need_c && !mc_metal_inarena(q->C)) ||
        (q->bias && !mc_metal_inarena(q->bias)) || !gemm_kernels())
        return 0;
    if (nb > 1 && ((u64)q->sa < (u64)q->lda * ac || (u64)q->sb < (u64)q->ldb * bc || (u64)q->sd < (u64)q->ldd * n))
        return 0; /* (the matrices of a batch one inside another) */
    if (async_mode < 0) {
        const char *e = getenv("MCUDA_METAL_ASYNC");
        async_mode = e && e[0] == '0' ? 0 : e && e[0] == '1' ? 2 : 1;
    }
    queued = async_mode && (async_mode == 2 || !mc_managed_live);
    mc_metal_hold++;
    if (!queued || nlater_obj + 5 > NLATER || nlater_mem + 3 > NLATER)
        mc_metal_sync(0);
    pool = pool_push();
    mcuda_lock(MC_LOCK_JOB);
    cb = M0(queue, "commandBuffer");
    /* A and B as floats */
#define AS_FLOATS(P, rows, cols, ld, stride, row_b, mat_b, hf) \
    do { \
        struct { u64 src, dst, sstride; u32 rows_, cols_, ld_, hlf; } cv; \
        t = (u8 *)arena_alloc((rows) * (cols) * nb * 4, 64); \
        if (!t) { rc = -1; break; } \
        later_mem[nlater_mem++] = t; \
        cv.src = (u64)((P) - arena), cv.dst = (u64)(t - arena), cv.sstride = (u64)(stride) * ((hf) ? 2 : 4); \
        cv.rows_ = (u32)(rows), cv.cols_ = (u32)(cols), cv.ld_ = (u32)(ld), cv.hlf = (u32)(hf); \
        gemm_run(cb, conv_pso, &cv, (unsigned long)sizeof cv, rows, cols, nb); \
        P = t, row_b = (rows) * 4, mat_b = (rows) * (cols) * 4, hf = 0; \
    } while (0)
    /* (MPS multiplies halves as they are, with float sums, but takes A and B of one type only, and the matrices of a
       batch only one right behind the other: the others are copied) */
    if ((ha && !hb) || (nb > 1 && (u64)q->sa != (u64)q->lda * ac))
        AS_FLOATS(A, ar, ac, q->lda, q->sa, a_row, a_mat, ha);
    if (rc > 0 && ((hb && !ha) || (nb > 1 && (u64)q->sb != (u64)q->ldb * bc)))
        AS_FLOATS(B, br, bc, q->ldb, q->sb, b_row, b_mat, hb);
#undef AS_FLOATS
    /* straight to D? Not when D is read as A or B while it is written */
    direct = !q->bias && !q->relu && (!need_c || q->C == q->D) && (nb == 1 || (u64)q->sd == (u64)q->ldd * n);
    if (direct && ((A == (const u8 *)q->A && A < D + (u64)q->sd * ed * nb + (u64)q->ldd * n * ed && D < A + a_mat * nb + a_row * ac) ||
                   (B == (const u8 *)q->B && B < D + (u64)q->sd * ed * nb + (u64)q->ldd * n * ed && D < B + b_mat * nb + b_row * bc)))
        direct = 0;
    if (rc > 0 && !direct) {
        t = (u8 *)arena_alloc(m * n * nb * 4, 64);
        if (!t)
            rc = -1;
        else
            later_mem[nlater_mem++] = t, T = t;
    }
    if (rc > 0) {
        if (nb == 1)
            a_mat = a_row * ac, b_mat = b_row * bc;
        ma = mps_matrix(A, ac, ar, nb, a_row, a_mat, ha);
        mb = mps_matrix(B, bc, br, nb, b_row, b_mat, hb);
        md = direct ? mps_matrix(D, n, m, nb, (u64)q->ldd * ed, nb == 1 ? (u64)q->ldd * ed * n : (u64)q->sd * ed, q->td_)
                    : mps_matrix(T, n, m, nb, m * 4, m * n * 4, 0);
        mm = mps_kernel(q->tb, q->ta, n, m, k, q->alpha, direct ? q->beta : 0.0f);
        if (!ma || !mb || !md || !mm)
            rc = -1;
        else {
            ((void (*)(id, id, unsigned long))msg)(mm, SEL("setBatchStart:"), 0UL);
            ((void (*)(id, id, unsigned long))msg)(mm, SEL("setBatchSize:"), (unsigned long)nb);
            ((void (*)(id, id, id, id, id, id))msg)(mm, SEL("encodeToCommandBuffer:leftMatrix:rightMatrix:resultMatrix:"), cb, mb, ma, md);
        }
    }
    if (rc > 0 && !direct) {
        struct { u64 t, c, d, bias, cstride, dstride; u32 m_, n_, ldc, ldd, dhalf, bhalf, flags; float beta; } ep;
        u64 es = q->td_ ? 2 : 4;
        ep.t = (u64)(T - arena), ep.c = need_c ? (u64)((const u8 *)q->C - arena) : 0, ep.d = (u64)(D - arena);
        ep.bias = q->bias ? (u64)((const u8 *)q->bias - arena) : 0;
        ep.cstride = (u64)q->sc * es, ep.dstride = (u64)q->sd * es;
        ep.m_ = (u32)m, ep.n_ = (u32)n, ep.ldc = (u32)q->ldc, ep.ldd = (u32)q->ldd, ep.dhalf = (u32)q->td_, ep.bhalf = (u32)q->tbias_;
        ep.flags = (u32)(need_c | (q->bias ? 2 : 0) | (q->relu ? 4 : 0));
        ep.beta = q->beta;
        gemm_run(cb, epi_pso, &ep, (unsigned long)sizeof ep, m, n, nb);
    }
    if (rc > 0) {
        M0(cb, "commit");
        if (queued) {
            if (last_cb)
                M0(last_cb, "release");
            last_cb = M0(cb, "retain");
            mc_metal_pending = 1;
            sprintf(last_name, "cublasLtMatmul");
        } else if (finish(cb, "cublasLtMatmul"))
            rc = -1;
    }
    mcuda_unlock(MC_LOCK_JOB);
    pool_pop(pool);
    if (!mc_metal_pending)
        later_flush();
    mc_metal_hold--;
    return rc;
}

#else
/* everywhere else: device memory is the C library's */
void *mc_dev_malloc(u64 n) { return malloc(n); }
void mc_dev_free(void *p) { free(p); }
#endif

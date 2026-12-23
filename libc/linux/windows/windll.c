/* windll.c - Windows' DLLs under dlopen and dlsym, and calls between them and our code. Our code calls as Linux does
   (rdi rsi rdx rcx r8 r9), a DLL as Windows does (rcx rdx r8 r9, 32 bytes above the return address for the callee, xmm6-15,
   rdi and rsi kept). So dlsym answers with a small piece of code that turns one into the other, and a function of ours
   that a DLL is to call is given to it as such a piece the other way round (__win_callback), which also gives a thread
   that Windows or a DLL made what our code expects of a thread. Integer and pointer arguments only, at most 16
   (8 for a callback); what Linux libraries are called here: libcuda.so.1 is nvcuda.dll (win_name).
   The driver functions that take a function of ours (cuLaunchHostFunc, cuStreamAddCallback, a graph's host nodes ...)
   are known by name and pass it through __win_callback: a program calls them as on Linux. */
#include <dlfcn.h>
#include <stdint.h>
#include <string.h>
#include "../src/thread.h"
#undef __syscall

typedef unsigned short W;
typedef uint32_t U4;
long __wincall(void *fn, long n, const long *args);
void *__win_sym(const char *name);
void __win_set_fs(void *fs);
extern void *__win_iat[3];
#define K(name, ...) __extension__({ static void *p_; if (!p_) p_ = __win_sym(#name); \
    const long a_[] = {__VA_ARGS__}; __wincall(p_, (long)(sizeof a_ / sizeof *a_), a_); })
#define L(x) ((long)(x))
#define CALL(fn, ...) __extension__({ const long a_[] = {__VA_ARGS__}; __wincall(fn, (long)(sizeof a_ / sizeof *a_), a_); })

void __win_tocall(void);  /* rax: the DLL's function; called as Linux calls */
void __win_fromcall(void); /* rax: our function; called as Windows calls */
void __win_attach(void);
__asm__(".text\n.balign 16\n.globl __win_tocall\n.type __win_tocall,%function\n__win_tocall:\n"
    " pushq %rbp\n movq %rsp, %rbp\n subq $128, %rsp\n" /* 32 the callee's, arguments 5 to 16 */
    " movq %r8, 32(%rsp)\n movq %r9, 40(%rsp)\n"
    /* (as many as there could be: what is above a caller's own arguments is its frame, and is only read) */
    " movups 16(%rbp), %xmm4\n movups %xmm4, 48(%rsp)\n movups 32(%rbp), %xmm4\n movups %xmm4, 64(%rsp)\n"
    " movups 48(%rbp), %xmm4\n movups %xmm4, 80(%rsp)\n movups 64(%rbp), %xmm4\n movups %xmm4, 96(%rsp)\n"
    " movups 80(%rbp), %xmm4\n movups %xmm4, 112(%rsp)\n"
    " movq %rcx, %r9\n movq %rdx, %r8\n movq %rsi, %rdx\n movq %rdi, %rcx\n"
    " call *%rax\n leave\n ret\n.size __win_tocall, . - __win_tocall\n"

    ".balign 16\n.globl __win_fromcall\n.type __win_fromcall,%function\n__win_fromcall:\n"
    " pushq %rbp\n movq %rsp, %rbp\n pushq %rdi\n pushq %rsi\n subq $224, %rsp\n" /* rsp: a multiple of 16 */
    " movups %xmm6, 48(%rsp)\n movups %xmm7, 64(%rsp)\n movups %xmm8, 80(%rsp)\n movups %xmm9, 96(%rsp)\n"
    " movups %xmm10, 112(%rsp)\n movups %xmm11, 128(%rsp)\n movups %xmm12, 144(%rsp)\n movups %xmm13, 160(%rsp)\n"
    " movups %xmm14, 176(%rsp)\n movups %xmm15, 192(%rsp)\n"
    " movq %rcx, 16(%rbp)\n movq %rdx, 24(%rbp)\n movq %r8, 32(%rbp)\n movq %r9, 40(%rbp)\n" /* (their place above us) */
    " movq %rax, 40(%rsp)\n"
    " cmpq $0, %gs:0x1678\n jne 1f\n call __win_attach\n"
    "1: movq 64(%rbp), %rax\n movq %rax, 0(%rsp)\n movq 72(%rbp), %rax\n movq %rax, 8(%rsp)\n"
    " movq 16(%rbp), %rdi\n movq 24(%rbp), %rsi\n movq 32(%rbp), %rdx\n movq 40(%rbp), %rcx\n"
    " movq 48(%rbp), %r8\n movq 56(%rbp), %r9\n cld\n call *40(%rsp)\n"
    " movups 48(%rsp), %xmm6\n movups 64(%rsp), %xmm7\n movups 80(%rsp), %xmm8\n movups 96(%rsp), %xmm9\n"
    " movups 112(%rsp), %xmm10\n movups 128(%rsp), %xmm11\n movups 144(%rsp), %xmm12\n movups 160(%rsp), %xmm13\n"
    " movups 176(%rsp), %xmm14\n movups 192(%rsp), %xmm15\n"
    " movq -8(%rbp), %rdi\n movq -16(%rbp), %rsi\n leave\n ret\n.size __win_fromcall, . - __win_fromcall\n");

/* ---- the pieces of code ----
   Pages of 256: "mov target(%rip), %rax; jmp *common(%rip)", written once and then only executed; the targets are in the
   page behind, filled in as they are asked for. They stay for good. */
#define NPER 256
struct page { unsigned char code[4096]; void *target[NPER]; void *common; int n; struct page *next; };
static struct page *pages[2]; /* to a DLL, from a DLL */
static struct { void *fn, *piece; } *memo[2];
static unsigned nmemo[2], capmemo[2];
static volatile int lock;

static void *walloc(size_t n) { return (void *)K(VirtualAlloc, 0, L(n), 0x3000, 4); }

static struct page *new_page(void *common)
{
    struct page *p = walloc(sizeof *p);
    U4 old;
    if (!p) return 0;
    p->common = common;
    for (int i = 0; i < NPER; i++) {
        unsigned char *c = p->code + 16 * i;
        const int32_t t = (int32_t)((char *)&p->target[i] - (char *)(c + 7)), j = (int32_t)((char *)&p->common - (char *)(c + 13));
        c[0] = 0x48; c[1] = 0x8b; c[2] = 0x05; memcpy(c + 3, &t, 4);
        c[7] = 0xff; c[8] = 0x25; memcpy(c + 9, &j, 4);
        c[13] = c[14] = c[15] = 0xcc;
    }
    if (!(int)K(VirtualProtect, L(p->code), 4096, 0x20, L(&old))) { K(VirtualFree, L(p), 0, 0x8000); return 0; }
    K(FlushInstructionCache, -1, L(p->code), 4096);
    return p;
}

static unsigned slot_of(int way, void *fn)
{
    unsigned h = (unsigned)(((uint64_t)fn * 0x9e3779b97f4a7c15u) >> 40) & (capmemo[way] - 1);
    while (memo[way][h].fn && memo[way][h].fn != fn) h = (h + 1) & (capmemo[way] - 1);
    return h;
}
static void *piece(int way, void *fn) /* the lock held */
{
    unsigned h;
    if (!fn) return 0;
    if (2 * (nmemo[way] + 1) > capmemo[way]) {
        const unsigned oc = capmemo[way];
        __typeof__(memo[0]) o = memo[way], n = walloc((oc ? 2 * oc : 512) * sizeof *n);
        if (!n) return 0;
        memo[way] = n; capmemo[way] = oc ? 2 * oc : 512;
        for (unsigned i = 0; i < oc; i++) if (o[i].fn) memo[way][slot_of(way, o[i].fn)] = o[i];
        if (o) K(VirtualFree, L(o), 0, 0x8000);
    }
    h = slot_of(way, fn);
    if (!memo[way][h].fn) {
        struct page *p = pages[way];
        if (!p || p->n == NPER) {
            if (!(p = new_page(way ? (void *)__win_fromcall : (void *)__win_tocall))) return 0;
            p->next = pages[way]; pages[way] = p;
        }
        p->target[p->n] = fn;
        memo[way][h].piece = p->code + 16 * p->n++;
        memo[way][h].fn = fn;
        nmemo[way]++;
    }
    return memo[way][h].piece;
}
static void *locked_piece(int way, void *fn)
{
    __lock(&lock);
    void *p = piece(way, fn);
    __unlock(&lock);
    return p;
}
/* What a Windows function at fn is called by from here; what a DLL calls our fn by (0 is 0), the same for the same fn. */
void *__win_function(void *fn) { return locked_piece(0, fn); }
void *__win_callback(void *fn)
{
    __libc_threaded = 1; /* (the DLL may call it on a thread of its own) */
    return locked_piece(1, fn);
}
/* and back: the function of ours behind a piece (itself if it is none) */
static void *callback_fn(void *p)
{
    __lock(&lock);
    for (struct page *g = pages[1]; g; g = g->next)
        if ((unsigned char *)p >= g->code && (unsigned char *)p < g->code + 4096) { p = g->target[((unsigned char *)p - g->code) / 16]; break; }
    __unlock(&lock);
    return p;
}

/* ---- a thread not made by pthread_create, in our code for the first time ---- */
static U4 fls = ~0u;
static volatile int fls_lock;

static void detach(void *p) /* (a callback of Windows' at the thread's end) */
{
    struct __pthread *td = p;
    if (!td || K(RtlDllShutdownInProgress, 0) & 255) return; /* (the process ends: the locks may be a dead thread's) */
    __thread_leave(td);
    void *map = td->map;
    __win_set_fs(0);
    K(VirtualFree, L(map), 0, 0x8000);
}

void __win_attach(void)
{
    /* No thread-local object may be touched before the area is there. The stack first: our code does not probe it page
       by page, and this one may be committed only as far as it was used. */
    char *low, *here = __builtin_frame_address(0);
    __asm__("movq %%gs:0x1478, %0" : "=r"(low)); /* TEB.DeallocationStack */
    low += 0x10000; /* (the guard pages stay) */
    if (here - low > 0x400000) low = here - 0x400000;
    for (volatile char *q = here; (char *)q > low; q -= 4096) (void)*q;
    const size_t size = (sizeof(struct __pthread) + __tls.bias + __tls.memsz + __tls.align + 4095) & ~4095ul;
    char *map = walloc(size);
    if (!map) __win_sym("memory for a thread of a DLL's"); /* (says so and ends the program) */
    char *tp = (char *)((unsigned long)(map + size - __tls.bias - __tls.memsz) & ~(__tls.align - 1));
    struct __pthread *td = (struct __pthread *)((unsigned long)(tp - sizeof *td) & ~15ul);
    __lock(&__thread_list_lock);
    __tls_fill(tp);
    td->fs = tp + __tls.bias + __tls.memsz - __TCB_SIZE;
    *(char **)td->fs = td->fs;
    td->next = __thread_list->next;
    td->prev = __thread_list;
    if (td->next) td->next->prev = td;
    __thread_list->next = td;
    __unlock(&__thread_list_lock);
    td->map = map;
    td->map_size = size;
    td->tid = (int)K(GetCurrentThreadId, 0);
    td->state = T_DETACHED;
    __win_set_fs(td->fs);
    __thread_enter(td);
    __lock(&fls_lock);
    if (fls == ~0u) fls = (U4)K(FlsAlloc, L(__win_callback((void *)detach)));
    __unlock(&fls_lock);
    if (fls != ~0u) K(FlsSetValue, fls, L(td));
}

/* ---- the driver's functions that take one of ours ---- */
static void *real_of(int k);
#define REAL(k) real_of(k)
enum { HOSTFUNC, HOSTFUNC_P, ADDCB, ADDCB_P, USEROBJ, GADDHOST, GHOSTSET, GHOSTEXEC, GHOSTGET, GADD, GADD2, GSET, GEXECSET, LOGS, ASYNC, GETPROC, GETPROC2, NREAL };
#define CB(p) L(__win_callback((void *)(p)))
struct hostnode { void *fn, *data; };                         /* CUDA_HOST_NODE_PARAMS (v2: more behind) */
struct nodeparams { int type, r[3]; struct hostnode host; long rest[28]; }; /* CUgraphNodeParams: 256 bytes; type 3: a host node */
_Static_assert(sizeof(struct nodeparams) == 256, "CUgraphNodeParams");
static struct hostnode *host1(struct hostnode *t, const struct hostnode *p)
{
    if (!p) return 0;
    t->fn = __win_callback(p->fn); t->data = p->data;
    return t;
}
static const struct nodeparams *node1(struct nodeparams *t, const struct nodeparams *p)
{
    if (!p || p->type != 3) return p;
    *t = *p;
    t->host.fn = __win_callback(p->host.fn);
    return t;
}
static int hostfunc(long s, long f, long d) { return (int)CALL(REAL(HOSTFUNC), s, CB(f), d); }
static int hostfunc_p(long s, long f, long d) { return (int)CALL(REAL(HOSTFUNC_P), s, CB(f), d); }
static int addcb(long s, long f, long d, long fl) { return (int)CALL(REAL(ADDCB), s, CB(f), d, fl); }
static int addcb_p(long s, long f, long d, long fl) { return (int)CALL(REAL(ADDCB_P), s, CB(f), d, fl); }
static int userobj(long o, long p, long f, long n, long fl) { return (int)CALL(REAL(USEROBJ), o, p, CB(f), n, fl); }
static int gaddhost(long n, long g, long d, long k, const struct hostnode *p)
{
    struct hostnode t;
    return (int)CALL(REAL(GADDHOST), n, g, d, k, L(host1(&t, p)));
}
static int ghostset(long n, const struct hostnode *p) { struct hostnode t; return (int)CALL(REAL(GHOSTSET), n, L(host1(&t, p))); }
static int ghostexec(long e, long n, const struct hostnode *p) { struct hostnode t; return (int)CALL(REAL(GHOSTEXEC), e, n, L(host1(&t, p))); }
static int ghostget(long n, struct hostnode *p)
{
    const int r = (int)CALL(REAL(GHOSTGET), n, L(p));
    if (!r && p) p->fn = callback_fn(p->fn);
    return r;
}
static int gadd(long n, long g, long d, long k, const struct nodeparams *p) { struct nodeparams t; return (int)CALL(REAL(GADD), n, g, d, k, L(node1(&t, p))); }
static int gadd2(long n, long g, long d, long dd, long k, const struct nodeparams *p)
{
    struct nodeparams t;
    return (int)CALL(REAL(GADD2), n, g, d, dd, k, L(node1(&t, p)));
}
static int gset(long n, const struct nodeparams *p) { struct nodeparams t; return (int)CALL(REAL(GSET), n, L(node1(&t, p))); }
static int gexecset(long e, long n, const struct nodeparams *p) { struct nodeparams t; return (int)CALL(REAL(GEXECSET), e, n, L(node1(&t, p))); }
static int logs(long f, long d, long h) { return (int)CALL(REAL(LOGS), CB(f), d, h); }
static int async(long dev, long f, long d, long h) { return (int)CALL(REAL(ASYNC), dev, CB(f), d, h); }
static void *ours(const char *name, void *fn);
static int getproc(const char *name, void **fn, long v, long fl)
{
    const int r = (int)CALL(REAL(GETPROC), L(name), L(fn), v, fl);
    if (!r && fn && *fn) *fn = ours(name, *fn);
    return r;
}
static int getproc2(const char *name, void **fn, long v, long fl, long st)
{
    const int r = (int)CALL(REAL(GETPROC2), L(name), L(fn), v, fl, st);
    if (!r && fn && *fn) *fn = ours(name, *fn);
    return r;
}
static struct { const char *name; void *ours; void *real; } special[NREAL] = {
    [HOSTFUNC] = {"cuLaunchHostFunc", (void *)hostfunc, 0}, [HOSTFUNC_P] = {"cuLaunchHostFunc_ptsz", (void *)hostfunc_p, 0},
    [ADDCB] = {"cuStreamAddCallback", (void *)addcb, 0}, [ADDCB_P] = {"cuStreamAddCallback_ptsz", (void *)addcb_p, 0},
    [USEROBJ] = {"cuUserObjectCreate", (void *)userobj, 0},
    [GADDHOST] = {"cuGraphAddHostNode", (void *)gaddhost, 0}, [GHOSTSET] = {"cuGraphHostNodeSetParams", (void *)ghostset, 0},
    [GHOSTEXEC] = {"cuGraphExecHostNodeSetParams", (void *)ghostexec, 0}, [GHOSTGET] = {"cuGraphHostNodeGetParams", (void *)ghostget, 0},
    [GADD] = {"cuGraphAddNode", (void *)gadd, 0}, [GADD2] = {"cuGraphAddNode_v2", (void *)gadd2, 0},
    [GSET] = {"cuGraphNodeSetParams", (void *)gset, 0}, [GEXECSET] = {"cuGraphExecNodeSetParams", (void *)gexecset, 0},
    [LOGS] = {"cuLogsRegisterCallback", (void *)logs, 0}, [ASYNC] = {"cuDeviceRegisterAsyncNotification", (void *)async, 0},
    [GETPROC] = {"cuGetProcAddress", (void *)getproc, 0}, [GETPROC2] = {"cuGetProcAddress_v2", (void *)getproc2, 0},
};
static void *real_of(int k) { return special[k].real; }
/* the DLL's function fn, called name, as our code calls it */
static void *ours(const char *name, void *fn)
{
    if (name[0] == 'c' && name[1] == 'u')
        for (int i = 0; i < NREAL; i++)
            if (!strcmp(name, special[i].name)) { special[i].real = fn; return special[i].ours; }
    return __win_function(fn);
}

/* ---- dlopen, dlsym, dlclose (dl.c asks here first) ---- */
#define NLIBS 64
static struct lib { long h; } opened[NLIBS];

static size_t wide(const char *p, W *w, size_t cap)
{
    const long n = K(MultiByteToWideChar, 65001, 0, L(p), -1, L(w), L(cap));
    for (long i = 0; i < n; i++) if (w[i] == '/') w[i] = '\\';
    return (size_t)n;
}
static int ends(const char *s, const char *e)
{
    const size_t n = strlen(s), k = strlen(e);
    if (n < k) return 0;
    for (s += n - k; *e; s++, e++) if ((*s >= 'A' && *s <= 'Z' ? *s + 32 : *s) != *e) return 0;
    return 1;
}
/* the Windows name of what is asked for, 0: not a DLL */
static const char *win_name(const char *path)
{
    static const struct { const char *lx, *win; } same[] = {
        {"libcuda.so", "nvcuda.dll"}, {"libnvidia-ml.so", "nvml.dll"}, {"libvulkan.so", "vulkan-1.dll"},
        {"libnvidia-ptxjitcompiler.so", "nvptxJitCompiler64.dll"}};
    const char *b = strrchr(path, '/');
    b = b ? b + 1 : path;
    if (ends(b, ".dll")) return path;
    for (size_t i = 0; i < sizeof same / sizeof *same; i++) {
        const size_t k = strlen(same[i].lx);
        if (!strncmp(b, same[i].lx, k) && (!b[k] || b[k] == '.')) return same[i].win;
    }
    return 0;
}
void *__win_dlopen(const char *path)
{
    W w[1100];
    const char *name = path ? win_name(path) : 0;
    char drive[1024];
    long h;
    if (!name || strlen(name) > 1000) return 0;
    if (!strncmp(name, "/mnt/", 5) && name[5] && name[6] == '/') { /* (as winsys.c reads paths) */
        drive[0] = name[5]; drive[1] = ':';
        strcpy(drive + 2, name + 6);
        name = drive;
    }
    if (!wide(name, w, 1024)) return 0;
    if (!strcmp(name, "nvptxJitCompiler64.dll")) {
        /* beside the driver itself (nvcuda64.dll, which nvcuda.dll loads from the driver's own directory) */
        W dir[1100];
        const long m = K(GetModuleHandleW, L(((const W[]){'n', 'v', 'c', 'u', 'd', 'a', '6', '4', '.', 'd', 'l', 'l', 0})));
        long n = m ? K(GetModuleFileNameW, m, L(dir), 1000) : 0;
        while (n > 0 && dir[n - 1] != '\\') n--;
        if (!n) return 0;
        memcpy(dir + n, w, (strlen(name) + 1) * 2);
        h = K(LoadLibraryExW, L(dir), 0, 0);
    } else if (strchr(name, '/') || strchr(name, '\\')) {
        W full[1100];
        if (!K(GetFullPathNameW, L(w), 1024, L(full), 0)) return 0;
        h = K(LoadLibraryExW, L(full), 0, 0x1100); /* what it needs: beside it, then the usual places */
    } else
        h = K(LoadLibraryExW, L(w), 0, name != path ? 0x800 : 0x1000); /* (the driver's: System32's alone) */
    if (!h) return 0;
    struct lib *r = 0;
    __lock(&lock);
    for (int i = 0; i < NLIBS && !r; i++) if (opened[i].h == h) r = &opened[i];
    for (int i = 0; i < NLIBS && !r; i++) if (!opened[i].h) { r = &opened[i]; r->h = h; }
    __unlock(&lock);
    return r;
}
int __win_dlhandle(void *handle) { return (struct lib *)handle >= opened && (struct lib *)handle < opened + NLIBS; }
void *__win_dlsym(void *handle, const char *name)
{
    struct { char *base, *abase; U4 aprot, p0; uint64_t size; U4 state, prot, type, p1; } m;
    void *p = (void *)CALL(__win_iat[0], ((struct lib *)handle)->h, L(name));
    if (!p) return 0;
    /* (an exported object is itself, a function what calls it) */
    if (K(VirtualQuery, L(p), L(&m), sizeof m) && !(m.prot & 0xf0)) return p;
    return ours(name, p);
}
int __win_dlclose(void *handle)
{
    /* (Windows counts the requests; the entry stays, for the next dlopen of it and for a handle used after the last) */
    return (int)K(FreeLibrary, ((struct lib *)handle)->h) ? 0 : -1;
}

/* ---- a file mapped at a place of the caller's (mmap: MAP_SHARED | MAP_FIXED) over a PROT_NONE mapping, a reservation ----
   Windows gives a reservation back whole or not at all, and maps a file only where nothing is reserved: the reservation
   is given back, the file mapped, and what was left and right of it reserved again. (Between the two another thread's
   allocation may come to lie there: then this fails.) Nothing may be committed in it. h: the file; the address, or -errno. */
long __win_map_fixed(char *a, long n, long h, long off, long prot)
{
    struct { char *base, *abase; U4 aprot, p0; uint64_t size; U4 state, prot, type, p1; } m;
    char *lo = 0, *hi = 0;
    U4 old;
    if (((long)a | off) & 65535) return -22;
    if (!K(VirtualQuery, L(a), L(&m), sizeof m)) return -22;
    if (m.state == 0x2000 && m.type == 0x20000) {
        lo = m.abase;
        for (hi = lo; K(VirtualQuery, L(hi), L(&m), sizeof m) && m.abase == lo && m.state != 0x10000; hi += m.size)
            if (m.state != 0x2000) return -12;
        if (a + n > hi) return -12;
    } else if (m.state != 0x10000) return -12;
    const long map = K(CreateFileMappingW, h, 0, 4, (off + n) >> 32, (off + n) & 0xffffffffL, 0);
    if (!map) return -13;
    if (lo) K(VirtualFree, L(lo), 0, 0x8000);
    const long p = K(MapViewOfFileEx, map, 2, off >> 32, off & 0xffffffffL, n, L(a));
    if (lo && lo < a) K(VirtualAlloc, L(lo), p ? a - lo : hi - lo, 0x2000, 1);
    if (hi > a + n && p) K(VirtualAlloc, L(a + n), hi - (a + n), 0x2000, 1);
    K(CloseHandle, map);
    if (!p) return -12;
    K(VirtualProtect, p, n, (prot & 2) ? 4 : (prot & 1) ? 2 : 1, L(&old));
    return p;
}

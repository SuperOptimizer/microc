/* asan.c: the run time of mcc's -fsanitize=address (src/asan.c puts the checks in): x86-64 Linux, static programs.

   Shadow: a byte for each 8 bytes of memory at (addr >> 3) + 0x7fff8000, mapped (without reserving memory) at the
   first call. 0: the 8 bytes may be used; 1-7: the first k; negative: none (ASAN_* below say why).
   Heap: malloc, free, realloc, calloc and the aligned ones go to the allocator here (stdlib.c's __mcc_asan_* hooks,
   set at the first call): a 64-byte redzone in front with the block's header (its size and where it was made), at
   least 32 bytes behind, and freed blocks kept poisoned in a quarantine (ASAN_OPTIONS=quarantine_size_mb=N,
   default 64) before they are given back. Stack: the compiler's redzones behind the frame slots at risk.
   A bad access prints a report like clang's (the kind, the access, a backtrace by the frame pointers, and for the
   heap the block and where it was made and freed: addresses, for addr2line -e PROG) and ends the program (exit 1).
   Only write, mmap and _exit are used: no stdio, no malloc. */
#if defined(__x86_64__) && defined(__linux__)
#include <stddef.h>

long write(int fd, const void *p, unsigned long n);
void _exit(int status);
void *mmap(void *addr, unsigned long n, int prot, int flags, int fd, long off);
char *getenv(const char *name);
void *memset(void *p, int c, unsigned long n);
void *memcpy(void *d, const void *s, unsigned long n);
int getpid(void);
#ifdef MCC_GLIBC_LIB
/* -mglibc (libmcc.a): the allocator here is the program's malloc and the rest (a program's own definitions are
   the ones its libraries call too); the blocks come from glibc's (__libc_malloc ...) */
void *__libc_malloc(unsigned long n);
void __libc_free(void *p);
void *__libc_realloc(void *p, unsigned long n);
#define __mcc_real_malloc __libc_malloc
#define __mcc_real_free __libc_free
#define __mcc_real_realloc __libc_realloc
#else
/* the static C library of mcc: its malloc calls the hooks set at the first call */
void *__mcc_real_malloc(unsigned long n);
void __mcc_real_free(void *p);
void *__mcc_real_realloc(void *p, unsigned long n);
extern void *(*__mcc_asan_malloc)(unsigned long, void *);
extern void (*__mcc_asan_free)(void *, void *);
extern void *(*__mcc_asan_realloc)(void *, unsigned long, void *);
extern void *(*__mcc_asan_memalign)(unsigned long, unsigned long, void *);
#endif

#ifdef __mcc_windows__
#define SHADOW_OFF 0x600000000000UL /* (above the library's arena, below the DLLs: lower down lie Windows' own page at 0x7ffe0000,
                                       stacks and heaps. A forked child has no shadow there) */
#else
#define SHADOW_OFF 0x7fff8000UL
#endif
#define SH(a) ((signed char *)(((unsigned long)(a) >> 3) + SHADOW_OFF))
#define ASAN_HEAP_LEFT ((signed char)0xfa)
#define ASAN_HEAP_RIGHT ((signed char)0xfb)
#define ASAN_FREED ((signed char)0xfd)
#define ASAN_STACK ((signed char)0xf2)
#define HDR 64
#define MAGIC 0x6d63632d6173616eUL /* "mcc-asan" */
#define NFR 5

typedef struct Hdr { /* in the left redzone, right before the block */
    unsigned long magic, size, base, state; /* state 1 in use, 2 freed (in the quarantine) */
    void *made[NFR - 1];
} Hdr;

static int inited;
static unsigned long qcap = 64UL << 20, qbytes;
static void **qring;
static unsigned long qhead, qn, qslots = 1 << 16;
static int qlock;

/* ---- output with no allocation ---- */
static void out(const char *s)
{
    unsigned long n = 0;
    while (s[n])
        n++;
    if (write(2, s, n) < 0)
        return;
}

static void outx(unsigned long v)
{
    char b[24];
    int k = 23;
    b[k] = 0;
    do {
        b[--k] = "0123456789abcdef"[v & 15];
        v >>= 4;
    } while (v);
    b[--k] = 'x';
    b[--k] = '0';
    out(b + k);
}

static void outd(unsigned long v)
{
    char b[24];
    int k = 23;
    b[k] = 0;
    do {
        b[--k] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    out(b + k);
}

/* the return addresses of the frames from fp up (by rbp: the frame of one of the entry points below, which have
   one, and above it the checked code's, which keeps rbp under -fsanitize=address) */
static int frames(void **pc, int max, void *fp0)
{
    unsigned long *fp = (unsigned long *)fp0;
    int n = 0;
    while (fp && n < max) {
        unsigned long *next = (unsigned long *)fp[0];
        pc[n++] = (void *)fp[1];
        if (next <= fp || (unsigned long)(next - fp) > (1UL << 20) || ((unsigned long)next & 7))
            break;
        fp = next;
    }
    return n;
}

static void trace(void *const *pc, int n)
{
    int k;
    for (k = 0; k < n && pc[k]; k++) {
        out("    #");
        outd((unsigned long)k);
        out(" ");
        outx((unsigned long)pc[k]);
        out("\n");
    }
}

/* ---- the shadow ---- */
static void poison(unsigned long a, unsigned long n, signed char v) /* a and n multiples of 8 */
{
    memset(SH(a), (unsigned char)v, n >> 3);
}

static void unpoison(unsigned long a, unsigned long n) /* a a multiple of 8 */
{
    memset(SH(a), 0, n >> 3);
    if (n & 7)
        *SH(a + (n & ~7UL)) = (signed char)(n & 7);
}

static void parse_options(void)
{
    const char *o = getenv("ASAN_OPTIONS"), *q;
    if (!o)
        return;
    for (q = o; *q; q++)
        if (!(q == o || q[-1] == ':' || q[-1] == ',' || q[-1] == ' '))
            continue;
        else if (!__builtin_strncmp(q, "quarantine_size_mb=", 19)) {
            unsigned long v = 0;
            for (q += 19; *q >= '0' && *q <= '9'; q++)
                v = v * 10 + (unsigned long)(*q - '0');
            qcap = v << 20;
            q--;
        }
}

static void *asan_malloc(unsigned long n, void *fp);
static void asan_free(void *p, void *fp);
static void *asan_realloc(void *p, unsigned long n, void *fp);
static void *asan_memalign(unsigned long al, unsigned long n, void *fp);

static void init(void)
{
    void *s;
    if (inited)
        return;
    inited = 1;
    /* the shadow of the user half of the address space: 16 TB of address space, pages made as they are touched */
    s = mmap((void *)SHADOW_OFF, 0x100000000000UL, 3, 0x02 | 0x20 | 0x4000 | 0x100000, -1, 0);
    if (s != (void *)SHADOW_OFF) {
        out("==mcc-asan==: cannot map the shadow memory at ");
        outx(SHADOW_OFF);
        out("\n");
        _exit(1);
    }
    parse_options();
    qring = (void **)mmap(0, qslots * sizeof(void *), 3, 0x02 | 0x20, -1, 0);
#ifndef MCC_GLIBC_LIB
    __mcc_asan_malloc = asan_malloc;
    __mcc_asan_free = asan_free;
    __mcc_asan_realloc = asan_realloc;
    __mcc_asan_memalign = asan_memalign;
#endif
}

/* (in libc.so, which every dynamically linked program loads, the run time starts at its first call: an instrumented
   program's first check. A constructor there mapped the 16 TB shadow in every program, and NVIDIA's driver then found
   no room for its own reservation: cuInit gave 2, out of memory. Blocks made before the start are freed as foreign.) */
#ifndef __MCC_LIBC_SO__
__attribute__((constructor)) static void asan_ctor(void)
{
    init();
}
#endif

/* ---- reports ---- */
static const char *kind_of(unsigned long a, signed char *shv)
{
    signed char s = *SH(a);
    if (s > 0 && s < 8)
        s = *SH(a + 8);
    *shv = s;
    switch ((unsigned char)s) {
    case 0xfa: case 0xfb:
        return "heap-buffer-overflow";
    case 0xfd:
        return "heap-use-after-free";
    case 0xf2:
        return "stack-buffer-overflow";
    }
    return "unknown-crash";
}

/* the heap block a bad address is in or next to: its header, or 0 */
static Hdr *block_of(unsigned long a)
{
    unsigned long g = a & ~7UL, k;
    signed char s = *SH(g);
    if (s == ASAN_HEAP_LEFT) { /* in front of a block: the block is to the right */
        for (k = 0; k < HDR / 8 + 2 && *SH(g) == ASAN_HEAP_LEFT; k++)
            g += 8;
    } else {
        for (k = 0; k < (1UL << 17) && *SH(g - 8) != ASAN_HEAP_LEFT; k++)
            g -= 8;
        if (*SH(g - 8) != ASAN_HEAP_LEFT)
            return 0;
    }
    if (((Hdr *)(g - HDR))->magic != MAGIC)
        return 0;
    return (Hdr *)(g - HDR);
}

static void report(unsigned long a, unsigned long size, int store, void *pc0, void *fp, const char *what)
{
    void *pc[32];
    int n = frames(pc, 32, fp);
    signed char sv;
    const char *kind = what ? what : kind_of(a, &sv);
    Hdr *h = 0;
    out("=================================================================\n==");
    outd((unsigned long)getpid());
    out("==ERROR: AddressSanitizer: ");
    out(kind);
    out(" on address ");
    outx(a);
    out(" at pc ");
    outx((unsigned long)pc0);
    out("\n");
    if (!what) {
        out(store ? "WRITE" : "READ");
        out(" of size ");
        outd(size);
        out(" at ");
        outx(a);
        out(" thread T0\n");
    }
    if (!n)
        pc[0] = pc0, n = 1;
    trace(pc, n);
    if (kind[0] == 'h' || what)
        h = block_of(a);
    if (h) {
        unsigned long u = (unsigned long)h + HDR;
        out(a < u ? "\n" : "\n");
        outx(a);
        if (a < u) {
            out(" is located ");
            outd(u - a);
            out(" bytes to the left of ");
        } else if (a >= u + h->size) {
            out(" is located ");
            outd(a - (u + h->size));
            out(" bytes to the right of ");
        } else {
            out(" is located ");
            outd(a - u);
            out(" bytes inside of ");
        }
        outd(h->size);
        out("-byte region [");
        outx(u);
        out(",");
        outx(u + h->size);
        out(")\n");
        if (h->state == 2) {
            out("freed by thread T0 here:\n");
            trace((void **)u, h->size / 8 < NFR ? (int)(h->size / 8) : NFR);
            out("\npreviously ");
        }
        out("allocated by thread T0 here:\n");
        trace(h->made, NFR - 1);
    }
    out("SUMMARY: AddressSanitizer: ");
    out(kind);
    out(" (addr2line -e PROGRAM for the lines)\n==ABORTING\n");
    _exit(1);
}

/* ---- the checks the compiler calls ---- */
static int bad_byte(unsigned long x)
{
    signed char s = *SH(x);
    return s && (s < 0 || (signed char)(x & 7) >= s);
}

/* the first bad byte of [a, a + n), or 0: the last byte of each granule decides (what may be used is a prefix) */
static unsigned long first_bad(unsigned long a, unsigned long n)
{
    unsigned long e = a + n, g, x;
    for (g = a & ~7UL; g < e; g += 8) {
        signed char s = *SH(g);
        if (!s)
            continue;
        x = g + 8 < e ? g + 7 : e - 1;
        if (bad_byte(x)) {
            for (x = g > a ? g : a; x < e && !bad_byte(x); x++)
                ;
            return x;
        }
    }
    return 0;
}

static void check(unsigned long a, unsigned long n, int store, void *pc, void *fp)
{
    unsigned long b;
    if (!inited)
        init();
    if (n <= 8 && ((a ^ (a + n - 1)) & ~7UL) == 0) { /* one granule */
        signed char s = *SH(a);
        if (!s || (s > 0 && (signed char)((a + n - 1) & 7) < s))
            return;
    }
    if (!n || !(b = first_bad(a, n)))
        return;
    report(b, n, store, pc, fp, 0);
}

#define LS(n)                                                                                                         \
    void __asan_load##n(unsigned long a) { check(a, n, 0, __builtin_return_address(0), __builtin_frame_address(0)); }                            \
    void __asan_store##n(unsigned long a) { check(a, n, 1, __builtin_return_address(0), __builtin_frame_address(0)); }
LS(1)
LS(2)
LS(4)
LS(8)
LS(16)

void __asan_loadn(unsigned long a, unsigned long n)
{
    check(a, n, 0, __builtin_return_address(0), __builtin_frame_address(0));
}

void __asan_storen(unsigned long a, unsigned long n)
{
    check(a, n, 1, __builtin_return_address(0), __builtin_frame_address(0));
}

void __asan_str(const char *s)
{
    unsigned long n = 0;
    if (!inited)
        init();
    if (!s)
        return;
    while (!bad_byte((unsigned long)s + n) && s[n])
        n++;
    check((unsigned long)s, n + 1, 0, __builtin_return_address(0), __builtin_frame_address(0));
}

void __asan_strcpy(char *d, const char *s)
{
    unsigned long n = 0;
    if (!inited)
        init();
    while (!bad_byte((unsigned long)s + n) && s[n])
        n++;
    check((unsigned long)s, n + 1, 0, __builtin_return_address(0), __builtin_frame_address(0));
    check((unsigned long)d, n + 1, 1, __builtin_return_address(0), __builtin_frame_address(0));
}

void __asan_strcat(char *d, const char *s)
{
    unsigned long n = 0, m = 0;
    if (!inited)
        init();
    while (!bad_byte((unsigned long)s + n) && s[n])
        n++;
    check((unsigned long)s, n + 1, 0, __builtin_return_address(0), __builtin_frame_address(0));
    while (!bad_byte((unsigned long)d + m) && d[m])
        m++;
    check((unsigned long)d, m + n + 1, 1, __builtin_return_address(0), __builtin_frame_address(0));
}

void __asan_stack_rz(unsigned long p, unsigned long usz, unsigned long tot)
{
    if (!inited)
        init();
    unpoison(p, usz);
    poison((p + usz + 7) & ~7UL, p + tot - ((p + usz + 7) & ~7UL), ASAN_STACK);
}

void __asan_stack_clear(unsigned long p, unsigned long tot)
{
    if (!inited)
        init();
    memset(SH(p), 0, tot >> 3);
}

/* ---- the heap ---- */
static void lock(void)
{
    while (__atomic_exchange_n(&qlock, 1, __ATOMIC_ACQUIRE))
        ;
}

static void unlock(void)
{
    __atomic_store_n(&qlock, 0, __ATOMIC_RELEASE);
}

static void *place(unsigned long base, unsigned long user, unsigned long n, void *fp)
{
    Hdr *h = (Hdr *)(user - HDR);
    unsigned long end = (user + n + 7) & ~7UL, tot = ((end + 32 - base) + 7) & ~7UL;
    poison(base & ~7UL, user - (base & ~7UL), ASAN_HEAP_LEFT);
    h->magic = MAGIC;
    h->size = n;
    h->base = base;
    h->state = 1;
    memset(h->made, 0, sizeof h->made);
    frames(h->made, NFR - 1, fp);
    unpoison(user, n);
    poison(end, base + tot - end, ASAN_HEAP_RIGHT);
    return (void *)user;
}

static void *asan_malloc(unsigned long n, void *fp)
{
    unsigned long base;
    if (n > (1UL << 46))
        return 0;
    base = (unsigned long)__mcc_real_malloc(HDR + ((n + 7) & ~7UL) + 40);
    if (!base)
        return 0;
    return place(base, base + HDR, n, fp);
}

static void *asan_memalign(unsigned long al, unsigned long n, void *fp)
{
    unsigned long base;
    if (al <= 16)
        return asan_malloc(n, fp);
    if (n > (1UL << 46) || (al & (al - 1)))
        return 0;
    base = (unsigned long)__mcc_real_malloc(HDR + al + ((n + 7) & ~7UL) + 40);
    if (!base)
        return 0;
    return place(base, (base + HDR + al - 1) & ~(al - 1), n, fp);
}

static void release(Hdr *h)
{
    unsigned long base = h->base, u = (unsigned long)h + HDR;
    unsigned long end = (((u + h->size + 7) & ~7UL) + 32 + 7) & ~7UL;
    h->magic = 0;
    memset(SH(base & ~7UL), 0, (end - (base & ~7UL)) >> 3);
    __mcc_real_free((void *)base);
}

static void asan_free(void *p, void *fp)
{
    unsigned long u = (unsigned long)p;
    Hdr *h;
    if (!p)
        return;
    if (*SH(u - 8) != ASAN_HEAP_LEFT) { /* not one of ours: made before the run time started, or not from malloc */
        if (*SH(u) == ASAN_HEAP_LEFT || *SH(u) == ASAN_FREED || *SH(u) == ASAN_HEAP_RIGHT)
            report(u, 0, 0, 0, fp, "bad-free");
        __mcc_real_free(p);
        return;
    }
    h = (Hdr *)(u - HDR);
    if (h->magic != MAGIC)
        report(u, 0, 0, 0, fp, "bad-free");
    if (h->state == 2)
        report(u, 0, 0, 0, fp, "attempting double-free");
    h->state = 2;
    {
        void *pc[NFR];
        int k, n = h->size / 8 < NFR ? (int)(h->size / 8) : NFR;
        memset(pc, 0, sizeof pc);
        frames(pc, NFR, fp);
        for (k = 0; k < n; k++)
            ((void **)u)[k] = pc[k];
    }
    poison(u, (h->size + 7) & ~7UL, ASAN_FREED);
    lock();
    if (qring && qcap) {
        while (qn && (qbytes + h->size > qcap || qn == qslots)) {
            Hdr *o = (Hdr *)((char *)qring[qhead] - HDR);
            qbytes -= o->size;
            qhead = (qhead + 1) % qslots;
            qn--;
            release(o);
        }
        qring[(qhead + qn) % qslots] = p;
        qn++;
        qbytes += h->size;
        unlock();
    } else {
        unlock();
        release(h);
    }
}

static void *asan_realloc(void *p, unsigned long n, void *fp)
{
    void *q;
    Hdr *h;
    if (!p)
        return asan_malloc(n, fp);
    if (*SH((unsigned long)p - 8) != ASAN_HEAP_LEFT) /* not ours */
        return __mcc_real_realloc(p, n);
    h = (Hdr *)((unsigned long)p - HDR);
    if (h->magic != MAGIC || h->state != 1)
        report((unsigned long)p, 0, 0, 0, fp, h->state == 2 ? "heap-use-after-free" : "bad-free");
    q = asan_malloc(n, fp);
    if (!q)
        return 0;
    memcpy(q, p, n < h->size ? n : h->size);
    asan_free(p, fp);
    return q;
}
#ifdef MCC_GLIBC_LIB
void *malloc(unsigned long n)
{
    init();
    return asan_malloc(n, __builtin_frame_address(0));
}

void free(void *p)
{
    init();
    asan_free(p, __builtin_frame_address(0));
}

void *calloc(unsigned long c, unsigned long n)
{
    void *p;
    init();
    if (n && c * n / n != c)
        return 0;
    p = asan_malloc(c * n, __builtin_frame_address(0));
    if (p)
        memset(p, 0, c * n);
    return p;
}

void *realloc(void *p, unsigned long n)
{
    init();
    return asan_realloc(p, n, __builtin_frame_address(0));
}

void *memalign(unsigned long al, unsigned long n)
{
    init();
    return asan_memalign(al, n, __builtin_frame_address(0));
}

void *aligned_alloc(unsigned long al, unsigned long n)
{
    init();
    return asan_memalign(al, n, __builtin_frame_address(0));
}

int posix_memalign(void **out, unsigned long al, unsigned long n)
{
    void *p;
    init();
    if (!al || (al & (al - 1)) || al % sizeof(void *))
        return 22;
    p = asan_memalign(al, n, __builtin_frame_address(0));
    if (!p)
        return 12;
    *out = p;
    return 0;
}

void *valloc(unsigned long n)
{
    init();
    return asan_memalign(4096, n, __builtin_frame_address(0));
}

unsigned long malloc_usable_size(void *p)
{
    if (!p || *SH((unsigned long)p - 8) != ASAN_HEAP_LEFT)
        return 0;
    return ((Hdr *)((unsigned long)p - HDR))->size;
}
#endif
#else
typedef int asan_none; /* (other targets: no run time) */
#endif

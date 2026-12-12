/* ioctlspy.c - LD_PRELOAD shim that logs every ioctl a process makes on /dev/nvidia* (the RM API) and on
   /dev/nvidia-uvm, one line each, to $IOCTLSPY (default stderr). It is how the ioctl stream of NVIDIA's own
   libcuda is recorded as the reference for nvrm.c (what it allocates, with which classes and parameter sizes, on
   the driver at hand). Built as a shared object:
       cc -O2 -shared -fPIC -o ioctlspy.so ioctlspy.c -ldl
   Lines:
       fd=N path ioc=0xREQ nr=0xNR size=S ret=R [decoded]
   with the RM escapes (alloc, control, free, map) decoded: class / command, handles, parameter size, status. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef unsigned int u32;
typedef unsigned long long u64;

static int (*real_ioctl)(int, unsigned long, void *);
static FILE *out;

static const char *fdpath(int fd, char *buf, size_t cap)
{
    char l[64];
    ssize_t n;
    snprintf(l, sizeof l, "/proc/self/fd/%d", fd);
    n = readlink(l, buf, cap - 1);
    buf[n > 0 ? n : 0] = 0;
    return buf;
}

static void hexdump(const unsigned char *p, unsigned n)
{
    unsigned i;
    for (i = 0; i < n && i < 512; i++)
        fprintf(out, "%02x", p[i]);
}

/* ---- the memory the CPU sees of the GPU's: mappings of /dev/nvidia* fds and host memory handed to the RM (OS
   descriptors), so that ioctlspy_dump_qmds can look for the QMDs and pushbuffers libcuda writes there ---- */
#include <sys/mman.h>
static struct { unsigned char *p; size_t n; int kind; } reg[4096];
static int nreg;
static void reg_add(void *p, size_t n, int kind)
{
    if (nreg < 4096)
        reg[nreg].p = p, reg[nreg].n = n, reg[nreg].kind = kind, nreg++;
}
static void reg_del(void *p)
{
    int i;
    for (i = 0; i < nreg; i++)
        if (reg[i].p == p)
            reg[i] = reg[--nreg];
}
static void *(*real_mmap)(void *, size_t, int, int, int, off_t);
static int (*real_munmap)(void *, size_t);
void *mmap(void *a, size_t n, int prot, int flags, int fd, off_t off)
{
    void *p;
    char path[256];
    if (!real_mmap)
        real_mmap = (void *(*)(void *, size_t, int, int, int, off_t))dlsym(RTLD_NEXT, "mmap");
    p = real_mmap(a, n, prot, flags, fd, off);
    if (p != MAP_FAILED && fd >= 0 && (prot & PROT_READ) && !strncmp(fdpath(fd, path, sizeof path), "/dev/nvidia", 11) &&
        !strstr(path, "uvm"))
        reg_add(p, n, 0);
    return p;
}
#undef mmap64 /* (a libc whose headers make mmap64 mmap) */
void *mmap64(void *a, size_t n, int prot, int flags, int fd, off_t off) { return mmap(a, n, prot, flags, fd, off); }
int munmap(void *p, size_t n)
{
    if (!real_munmap)
        real_munmap = (int (*)(void *, size_t))dlsym(RTLD_NEXT, "munmap");
    reg_del(p);
    return real_munmap(p, n);
}

/* QMD V05 (Blackwell) candidates: 256-aligned, major version 5, block dim x == bx, grid width == gx; each printed
   once with its address (and n counted), then the pushbuffer words around the first SEND_PCAS_A methods */
#include <setjmp.h>
#include <signal.h>
static sigjmp_buf jb;
static void on_segv(int s)
{
    (void)s;
    siglongjmp(jb, 1);
}
static unsigned long long first_dep;
/* the DEPENDENT_QMD0_POINTER (<< 8) of the first candidate the last dump found: a device address */
unsigned long long ioctlspy_first_dep(void) { return first_dep; }
void ioctlspy_dump_qmds(const char *tag, unsigned bx, unsigned gx, int max)
{
    int i, shown = 0, pcas = 0;
    long n = 0;
    volatile size_t o;
    struct sigaction sa, old1, old2;
    if (!out)
        out = stderr;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_segv;
    sigaction(SIGSEGV, &sa, &old1);
    sigaction(SIGBUS, &sa, &old2);
    for (i = 0; i < nreg; i++) {
        const unsigned char *b = reg[i].p;
        o = 0;
        if (sigsetjmp(jb, 1)) { /* (a page that cannot be read: skip to the next page) */
            o = (o + 4096) & ~(size_t)4095;
            if (o >= reg[i].n)
                continue;
        }
        for (; o + 384 <= reg[i].n; o += 256) {
            const unsigned char *q = b + o;
            unsigned w, g;
            if ((q[58] >> 4) != 5)
                continue;
            w = q[136] | q[137] << 8;
            memcpy(&g, q + 156, 4);
            if (w != bx || g != gx)
                continue;
            n++;
            if (!first_dep) {
                unsigned dp;
                memcpy(&dp, q + 48, 4);
                first_dep = (unsigned long long)dp << 8;
            }
            if (shown < max) {
                fprintf(out, "QMD %s region %d kind %d +0x%zx at %p: ", tag, i, reg[i].kind, o, (void *)q);
                hexdump(q, 384);
                fputc('\n', out);
                shown++;
            }
        }
    }
    fprintf(out, "QMD %s: %ld candidates (bx %u gx %u) in %d regions\n", tag, n, bx, gx, nreg);
    for (i = 0; i < nreg && pcas < max; i++) {
        const unsigned *b = (const unsigned *)reg[i].p;
        size_t nw = reg[i].n / 4;
        static volatile size_t k;
        k = 4;
        if (sigsetjmp(jb, 1)) {
            k = ((k * 4 + 4096) & ~(size_t)4095) / 4 + 4;
            if (k + 12 >= nw)
                continue;
        }
        for (; k + 12 < nw && pcas < max; k++)
            if ((b[k] & 0x1fff) == (0x2b4 >> 2) && ((b[k] >> 16) & 0x1fff) >= 1) {
                size_t j;
                fprintf(out, "PB %s region %d +0x%zx:", tag, i, k * 4);
                for (j = k - 4; j < k + 12; j++)
                    fprintf(out, " %08x", b[j]);
                fputc('\n', out);
                pcas++;
            }
    }
    sigaction(SIGSEGV, &old1, 0);
    sigaction(SIGBUS, &old2, 0);
}

int ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    void *arg;
    int r;
    char path[256];
    unsigned nr = req & 0xff, size = (req >> 16) & 0x3fff;
    struct { u32 hRoot, hParent, hNew, hClass; u64 pParams; u32 paramsSize, status; } *a;
    /* (libcuda allocates with NVOS64: 48 bytes, the access rights and flags before the size) */
    struct { u32 hRoot, hParent, hNew, hClass; u64 pParams, pRights; u32 paramsSize, flags, status; } *a64;
    struct { u32 hClient, hObject, cmd, flags; u64 params; u32 paramsSize, status; } *c;
    unsigned char pre[512];
    va_start(ap, req);
    arg = va_arg(ap, void *);
    va_end(ap);
    if (!real_ioctl)
        real_ioctl = (int (*)(int, unsigned long, void *))dlsym(RTLD_NEXT, "ioctl");
    if (!out) {
        const char *f = getenv("IOCTLSPY");
        out = f ? fopen(f, "w") : stderr;
        if (!out)
            out = stderr;
        setvbuf(out, 0, _IOLBF, 0);
    }
    fdpath(fd, path, sizeof path);
    if (strncmp(path, "/dev/nvidia", 11))
        return real_ioctl(fd, req, arg);
    /* the parameters as they went in (RM writes outputs into the same struct) */
    a = arg;
    a64 = arg;
    c = arg;
    if (!strstr(path, "uvm") && nr == 0x2b && size == 48 && a64->pParams && a64->paramsSize <= sizeof pre)
        memcpy(pre, (void *)(size_t)a64->pParams, a64->paramsSize);
    else if (!strstr(path, "uvm") && nr == 0x2b && a->pParams && a->paramsSize <= sizeof pre)
        memcpy(pre, (void *)(size_t)a->pParams, a->paramsSize);
    if (!strstr(path, "uvm") && nr == 0x2a && c->params && c->paramsSize <= sizeof pre)
        memcpy(pre, (void *)(size_t)c->params, c->paramsSize);
    r = real_ioctl(fd, req, arg);
    if (strstr(path, "uvm")) {
        fprintf(out, "fd=%d %s uvm=%lu ret=%d\n", fd, path, req, r);
        return r;
    }
    fprintf(out, "fd=%d %s nr=0x%x size=%u ret=%d", fd, path, nr, size, r);
    if (nr == 0x2b && size == 48) {
        fprintf(out, " ALLOC64 class=0x%x parent=0x%x new=0x%x psize=%u flags=0x%x status=0x%x in=", a64->hClass, a64->hParent,
                a64->hNew, a64->paramsSize, a64->flags, a64->status);
        if (a64->pParams && a64->paramsSize <= sizeof pre)
            hexdump(pre, a64->paramsSize);
    } else if (nr == 0x2b) {
        fprintf(out, " ALLOC class=0x%x parent=0x%x new=0x%x psize=%u status=0x%x in=", a->hClass, a->hParent, a->hNew,
                a->paramsSize, a->status);
        if (a->pParams && a->paramsSize <= sizeof pre)
            hexdump(pre, a->paramsSize);
    } else if (nr == 0x2a) {
        fprintf(out, " CONTROL obj=0x%x cmd=0x%x psize=%u status=0x%x in=", c->hObject, c->cmd, c->paramsSize, c->status);
        if (c->params && c->paramsSize <= sizeof pre)
            hexdump(pre, c->paramsSize);
    } else if (nr == 0x29) {
        u32 *f = arg;
        fprintf(out, " FREE parent=0x%x obj=0x%x status=0x%x", f[1], f[2], f[3]);
    } else if (nr == 0x27 && size >= 48) { /* NVOS02 (+fd): an OS descriptor gives the RM host memory at pMemory */
        u32 *w = arg;
        u64 pm, lim;
        memcpy(&pm, w + 6, 8);
        memcpy(&lim, w + 8, 8);
        if (w[3] == 0x71 && !w[10] && pm)
            reg_add((void *)(size_t)pm, (size_t)lim + 1, 1);
        fprintf(out, " ALLOC_MEMORY class=0x%x new=0x%x p=0x%llx size=0x%llx status=0x%x", w[3], w[2], pm, lim + 1, w[10]);
    } else if (nr == 0x4e || nr == 0x57 || nr == 0xc8 || nr == 0xc9 || nr == 0xd2 || nr == 0xca) {
        fprintf(out, " raw=");
        hexdump(arg, size);
    }
    fputc('\n', out);
    return r;
}

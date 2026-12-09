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
    } else if (nr == 0x4e || nr == 0x57 || nr == 0x27 || nr == 0xc8 || nr == 0xc9 || nr == 0xd2 || nr == 0xca) {
        fprintf(out, " raw=");
        hexdump(arg, size);
    }
    fputc('\n', out);
    return r;
}

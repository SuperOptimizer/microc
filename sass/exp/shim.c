/* shim.c - a stand-in for libcuda.so.1 that edits every cubin on its way to
 * the driver.  It opens the real one itself and forwards every entry
 * mcudahw asks for (the names are read from cuda/hw/hw.h):
 *
 *   sh mkshim.sh libsassshim.so ../../cuda/hw/hw.h
 *   MCUDA_LIBCUDA=$PWD/libsassshim.so SASS_PASS=nop  program
 *
 * cuModuleLoadData of an ELF image: the image is run through the pass.
 * cuModuleLoadDataEx of PTX text: linked by the driver (cuLinkCreate /
 * cuLinkAddData / cuLinkComplete) into a cubin, which is then treated the
 * same way.
 *   SASS_PASS   the pass (see ../pass.h); unset or "none": bytes untouched
 *   SASS_DUMP   a directory: every image before (N.in.o) and after (N.out.o)
 *   SASS_LOG    1: a line per module on stderr */
#define _GNU_SOURCE
#include "../pass.h"
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>

typedef int CUresult;
typedef void *CUmodule;
typedef void *CUlink;

static CUresult (*real_load)(CUmodule *, const void *);
static CUresult (*real_create)(unsigned, int *, void **, CUlink *);
static CUresult (*real_add)(CUlink, int, void *, size_t, const char *, unsigned, int *, void **);
static CUresult (*real_complete)(CUlink, void **, size_t *);
static CUresult (*real_destroy)(CUlink);
static CUresult (*real_init)(unsigned);
static int serial;

/* The run time takes each entry from this object by name and its dlsym does
 * not look through the objects this one needs, so every entry is here: a
 * jump through a table (shimfwd.S, written by mkshim.sh) that cuInit fills. */
extern const char *const sassshim_names[];
extern void *sassshim_slots[];
static void *lib;

static void resolve(void)
{
    int i;
    const char *name = getenv("SASS_LIBCUDA");
    if (lib) return;
    lib = dlopen(name && name[0] ? name : "libcuda.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!lib) {
        fprintf(stderr, "sassshim: the driver cannot be loaded\n");
        abort();
    }
    for (i = 0; sassshim_names[i]; i++) sassshim_slots[i] = dlsym(lib, sassshim_names[i]);
    real_load = (CUresult(*)(CUmodule *, const void *))dlsym(lib, "cuModuleLoadData");
    real_create = (CUresult(*)(unsigned, int *, void **, CUlink *))dlsym(lib, "cuLinkCreate_v2");
    real_add = (CUresult(*)(CUlink, int, void *, size_t, const char *, unsigned, int *, void **))dlsym(lib, "cuLinkAddData_v2");
    real_complete = (CUresult(*)(CUlink, void **, size_t *))dlsym(lib, "cuLinkComplete");
    real_destroy = (CUresult(*)(CUlink))dlsym(lib, "cuLinkDestroy");
    real_init = (CUresult(*)(unsigned))dlsym(lib, "cuInit");
    if (!real_load || !real_create || !real_add || !real_complete || !real_destroy || !real_init) {
        fprintf(stderr, "sassshim: the driver's entries cannot be found\n");
        abort();
    }
}

CUresult cuInit(unsigned flags)
{
    resolve();
    return real_init(flags);
}

static void dump(const char *kind, int n, const unsigned char *p, size_t len)
{
    const char *d = getenv("SASS_DUMP");
    char fn[1200];
    FILE *f;
    if (!d || !d[0] || strlen(d) > 1000) return;
    sprintf(fn, "%s/%d.%d.%s.o", d, (int)getpid(), n, kind);
    f = fopen(fn, "wb");
    if (!f) return;
    fwrite(p, 1, len, f);
    fclose(f);
}

static size_t elf_size(const unsigned char *b)
{
    unsigned long shoff, phoff, end, e;
    unsigned shnum, phnum, i;
    memcpy(&phoff, b + 32, 8);
    memcpy(&shoff, b + 40, 8);
    phnum = b[56] | b[57] << 8;
    shnum = b[60] | b[61] << 8;
    end = shoff + 64ul * shnum;
    e = phoff + 56ul * phnum;
    if (e > end) end = e;
    for (i = 0; i < shnum; i++) {
        const unsigned char *s = b + shoff + 64ul * i;
        unsigned type;
        unsigned long off, size;
        memcpy(&type, s + 4, 4);
        memcpy(&off, s + 24, 8);
        memcpy(&size, s + 32, 8);
        if (type != 8 && off + size > end) end = off + size;
    }
    return end;
}

static CUresult load_elf(CUmodule *m, const unsigned char *img)
{
    size_t len = elf_size(img), olen = 0;
    unsigned char *out = 0;
    const char *pass = getenv("SASS_PASS");
    char why[256];
    int n = __sync_fetch_and_add(&serial, 1), r;
    CUresult cr;
    dump("in", n, img, len);
    if (!pass || !pass[0] || !strcmp(pass, "none"))
        return real_load(m, img);
    why[0] = 0;
    r = sp_run(pass, img, len, &out, &olen, why);
    if (getenv("SASS_LOG"))
        fprintf(stderr, "sassshim: module %d: %lu -> %lu bytes, pass %s: %s\n", n, (unsigned long)len,
                (unsigned long)olen, pass, r ? why : "ok");
    if (r) {
        fprintf(stderr, "sassshim: module %d: pass %s failed: %s\n", n, pass, why);
        if (getenv("SASS_STRICT")) abort();
        return real_load(m, img);
    }
    dump("out", n, out, olen);
    cr = real_load(m, out);
    free(out);
    return cr;
}

CUresult cuModuleLoadData(CUmodule *m, const void *image)
{
    const unsigned char *b = (const unsigned char *)image;
    resolve();
    if (b[0] == 0x7f && b[1] == 'E' && b[2] == 'L' && b[3] == 'F')
        return load_elf(m, b);
    return real_load(m, image);
}

CUresult cuModuleLoadDataEx(CUmodule *m, const void *image, unsigned nopt, int *opt, void **val)
{
    const unsigned char *b = (const unsigned char *)image;
    CUlink link;
    void *cubin;
    size_t size;
    CUresult r;
    resolve();
    if (b[0] == 0x7f && b[1] == 'E' && b[2] == 'L' && b[3] == 'F')
        return load_elf(m, b);
    r = real_create(nopt, opt, val, &link);
    if (r) return r;
    r = real_add(link, 1 /* CU_JIT_INPUT_PTX */, (void *)image, strlen((const char *)image) + 1, "sassshim", 0, 0, 0);
    if (!r) r = real_complete(link, &cubin, &size);
    if (!r) r = load_elf(m, (const unsigned char *)cubin);
    real_destroy(link);
    return r;
}

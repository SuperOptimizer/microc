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
 *   SASS_PASS   the pass (see ../pass.h); unset or "none": bytes untouched;
 *               "px": our own code for the kernels our front end takes (../pxpass.c), from the PTX the
 *               cubin was linked of (the run time's cache must be off: MCUDA_CACHE=)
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

/* SASS_PASS=px wants the PTX a cubin was made of: the texts of every link (cuLinkAddData_v2) are kept
 * until the link is destroyed, and the image cuLinkComplete hands out is known by its address. */
#define MAXLINK 64
#define MAXTEXT 64
static struct lk {
    CUlink link;
    char *text[MAXTEXT];
    int ntext;
    const void *cubin;
} links[MAXLINK];
static volatile int lk_lock;
static void lock(void) { while (__sync_lock_test_and_set(&lk_lock, 1)) ; }
static void unlock(void) { __sync_lock_release(&lk_lock); }

static struct lk *lk_find(CUlink link, int make)
{
    int i;
    for (i = 0; i < MAXLINK; i++)
        if (links[i].link == link) return &links[i];
    if (make)
        for (i = 0; i < MAXLINK; i++)
            if (!links[i].link) {
                links[i].link = link;
                links[i].ntext = 0;
                links[i].cubin = 0;
                return &links[i];
            }
    return 0;
}

static int is_px(void)
{
    const char *pass = getenv("SASS_PASS");
    return pass && !strcmp(pass, "px");
}

static CUresult load_elf_px(CUmodule *m, const unsigned char *img, const char *const *text, int ntext)
{
    size_t len = elf_size(img), olen = 0;
    unsigned char *out = 0;
    char why[256];
    int n = __sync_fetch_and_add(&serial, 1), r, i;
    CUresult cr;
    dump("in", n, img, len);
    {
        const char *d = getenv("SASS_DUMP");
        for (i = 0; d && d[0] && strlen(d) < 1000 && i < ntext; i++) {
            char fn[1200];
            FILE *f;
            sprintf(fn, "%s/%d.%d.%d.ptx", d, (int)getpid(), n, i);
            f = fopen(fn, "wb");
            if (f) {
                fwrite(text[i], 1, strlen(text[i]), f);
                fclose(f);
            }
        }
    }
    why[0] = 0;
    r = sp_run_px(text, ntext, img, len, &out, &olen, why);
    if (r) {
        fprintf(stderr, "sassshim: module %d: pass px failed: %s\n", n, why);
        if (getenv("SASS_STRICT")) abort();
        return real_load(m, img);
    }
    dump("out", n, out, olen);
    cr = real_load(m, out);
    if (cr) fprintf(stderr, "sassshim: module %d: pass px: the driver refuses the module (%d)\n", n, (int)cr);
    free(out);
    return cr;
}

CUresult cuLinkAddData_v2(CUlink link, int type, void *data, size_t size, const char *name, unsigned nopt, int *opt, void **val)
{
    resolve();
    if (type == 1 && is_px()) {
        struct lk *l;
        lock();
        l = lk_find(link, 1);
        if (l && l->ntext < MAXTEXT) {
            char *t = (char *)malloc(size + 1);
            memcpy(t, data, size);
            t[size] = 0;
            l->text[l->ntext++] = t;
        }
        unlock();
    }
    return real_add(link, type, data, size, name, nopt, opt, val);
}

CUresult cuLinkComplete(CUlink link, void **cubin, size_t *size)
{
    CUresult r;
    resolve();
    r = real_complete(link, cubin, size);
    if (!r && is_px()) {
        struct lk *l;
        lock();
        l = lk_find(link, 0);
        if (l) l->cubin = *cubin;
        unlock();
    }
    return r;
}

CUresult cuLinkDestroy(CUlink link)
{
    struct lk *l;
    resolve();
    lock();
    l = lk_find(link, 0);
    if (l) {
        int i;
        for (i = 0; i < l->ntext; i++) free(l->text[i]);
        l->ntext = 0;
        l->cubin = 0;
        l->link = 0;
    }
    unlock();
    return real_destroy(link);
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
    {
        /* SASS_MODS=lo:hi: the pass only for modules lo .. hi-1, in the order they are loaded (to find the
           one a pass breaks) */
        const char *e = getenv("SASS_MODS");
        int lo = 0, hi = 0x7fffffff;
        if (e) {
            /* (by hand: the C library the tests run with has neither sscanf nor strtol as glibc's headers name them) */
            const char *q = e;
            for (lo = 0; *q >= '0' && *q <= '9'; q++) lo = lo * 10 + (*q - '0');
            if (*q == ':')
                for (hi = 0, q++; *q >= '0' && *q <= '9'; q++) hi = hi * 10 + (*q - '0');
            if (n < lo || n >= hi) return real_load(m, img);
        }
    }
    if (!strcmp(pass, "px")) {
        /* a cubin of a link that is still there: its texts; any other (the run time's cache): untouched */
        struct lk *l = 0;
        const char *text[MAXTEXT];
        int i, nt = 0;
        lock();
        for (i = 0; i < MAXLINK; i++)
            if (links[i].link && links[i].cubin == (const void *)img) l = &links[i];
        for (i = 0; l && i < l->ntext; i++) text[nt++] = l->text[i];
        unlock();
        if (!l) {
            fprintf(stderr, "sassshim: module %d: pass px: a cubin without its PTX, untouched\n", n);
            return real_load(m, img);
        }
        return load_elf_px(m, img, text, nt);
    }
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
    if (!r && is_px()) {
        const char *text[1];
        text[0] = (const char *)image;
        r = load_elf_px(m, (const unsigned char *)cubin, text, 1);
    } else if (!r) {
        r = load_elf(m, (const unsigned char *)cubin);
    }
    real_destroy(link);
    return r;
}

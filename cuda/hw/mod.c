/* mcudahw: the modules of PTX that the compiler left in the program, on the device. A translation unit's
   module may name what another defines (a device function, a device global), so the units that share a name
   are linked together by the driver (cuLink*), once, when one of their kernels is first launched; the others
   stay modules of their own. What the driver made is kept in a file, so that its PTX compiler runs once for
   a given text and not in every process.
   A device global is, for the compiler, a host object that the PTX names (.extern .global) and the module
   record lists with its address. Here the object on the device is another one: a data module of the group
   defines it, it starts with the bytes of the host object, and the host address is only its name for
   cudaMemcpyToSymbol and the like.
   A __constant__ object (.extern .const) is one too, but kernels read it from the constant bank (ld.const): each
   kernel's module defines its own .const copy, filled from the device's block at the kernel's first launch (on the
   launch's stream), and a copy to the symbol writes the block and every loaded copy on that device. */
#include "hw.h"
#define MCUDA_FACTS_READ
#define MCUDA_FACTS_HOLD
#include "../facts.h"
#include "../../sass/remark.h"
#include <mcuda.h>
#include <mcuda_pack.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <dlfcn.h>
#include <spawn.h>
#include <pthread.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/file.h>

/* sass.c: our own compiler from PTX to a cubin (sass/px_elf.h) */
int hw_sass_cubin(const char *const *text, int ntext, unsigned char **out, size_t *olen, char *why);
extern const char hw_sass_stamp[];

typedef unsigned long long u64;

typedef struct {
    char *name;    /* in the PTX of the units */
    char *devname; /* in the linked module: the same unless two objects have one name */
    char *host;
    size_t size;
    unsigned align;
    CUdeviceptr dev[HW_MAXDEV]; /* on each device (each starts with the host object's bytes) */
    int mod; /* a module that names it */
    int cnst; /* __constant__: the kernels' modules have copies of their own */
    CUdeviceptr *cc[HW_MAXDEV]; /* those copies on each device */
    int ncc[HW_MAXDEV], capcc[HW_MAXDEV];
} Glob;

/* a definition or a declaration in a module's text */
typedef struct {
    const char *name;
    int len, kind;       /* IT_* */
    const char *b, *e;   /* its text: a function with its body, or one line */
    const char *pb, *pe; /* a function's declaration ahead of the bodies, if there is one */
} Item;

/* a kernel that was asked for: a module of the driver's for itself, on device 0; on the others in more[device]
   (a module belongs to a context, so each device loads its own, from the same cache file) */
typedef struct Kern {
    CUhandle module, f;
    int tried, err;
    struct Kern *more;
    int nkc;          /* its __constant__ copies: globs kc[i] at kcd[i], */
    int *kc;
    CUdeviceptr *kcd;
    int kcinit;       /* to be filled from the device's blocks at the next launch */
    int mod, item;    /* MCUDA_SPEC: where its text is, */
    unsigned char *pty; /* the words of its parameters (1: read as an integer; 2: the high half of one of 64 bits), */
    unsigned short *pw; /* parameter k's first word pw[k] and its words pw[np + k], */
    int np, nw, dims; /* and whether its text reads the block's (1) and the grid's (2) sizes */
    int nocap;        /* its text sets its registers itself (.maxnreg, setmaxnreg): no cap is tried on it */
    int hasmin;       /* its text asks for so many blocks a processor (.minnctapersm), which caps its registers too */
    int sx;           /* MCUDA_SASS=auto / super (sxrun.h): 1 to be searched at its first launch, 2 decided, 3 being searched */
    char **sxt, *sxk, *sxp; /* (its texts, its name, the file of the choice) */
    int sxn;
} Kern;

typedef struct {
    char *p;
    size_t len, cap;
} Str;

typedef struct {
    struct __mcuda_module *m;
    const char *packed;   /* a packed record (mcuda_pack.h) whose bodies are not unpacked yet: m->ptx holds its declarations */
    const char *body;     /* the text after the declarations */
    char **ext;           /* the functions it declares and does not define, without their "__mcuda_" */
    int *extdef, next;    /* and the module that defines each, -1: the library */
    int *glob, nglob;     /* its device globals */
    char **globname;      /* by the names it uses */
    int indexed;          /* index_mod was here: */
    Item *items;
    int nitems;
    int *htab;            /* names to items and device globals: lookup */
    unsigned nhtab;
    Str common;           /* the declarations that every kernel's text gets */
    Kern *kern;           /* by item */
} Mod;

static Mod *mods;
static int nmods, capmods;
static Glob *globs;
static int nglobs, capglobs;
static struct __mcuda_module **pending; /* registered, not yet looked at */
static int npending, cappending;
static int section_done;

/* every device function that a module defines, to find the one another module calls */
typedef struct {
    const char *name;
    int len, mod;
} Def;
static Def *defs;
static int ndefs, capdefs;
static Def *kdefs; /* and every kernel */
static int nkdefs, capkdefs;

static void *xrealloc(void *p, size_t n)
{
    p = realloc(p, n ? n : 1);
    if (!p) {
        fprintf(stderr, "mcuda: out of memory\n");
        abort();
    }
    return p;
}

static char *xstrndup(const char *s, size_t n)
{
    char *d = (char *)xrealloc(0, n + 1);
    memcpy(d, s, n);
    d[n] = 0;
    return d;
}

static int isid(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$';
}

void hw_prof_start(void); /* prof.c */

void __mcuda_register(struct __mcuda_module *m)
{
    int i, known;
    if (!m)
        return;
    hw_prof_start();
    hw_lock();
    for (i = 0; i < npending && pending[i] != m; i++)
        ;
    known = i < npending;
    for (i = 0; i < nmods; i++)
        known |= mods[i].m == m;
    if (!known) {
        if (npending == cappending) {
            cappending = cappending ? 2 * cappending : 64;
            pending = (struct __mcuda_module **)xrealloc(pending, (size_t)cappending * sizeof *pending);
        }
        pending[npending++] = m;
    }
    hw_unlock();
}

extern struct __mcuda_module *__start_mcuda_modules[] __attribute__((weak));
extern struct __mcuda_module *__stop_mcuda_modules[] __attribute__((weak));

/* ---- the size of a host object from the program's symbol table, for PTX that does not say it ---- */

static struct {
    u64 value, size;
} *esyms;
static long nesyms = -1;

static u64 rd(const unsigned char *p, int n)
{
    u64 v = 0;
    while (n--)
        v = v << 8 | p[n];
    return v;
}

extern int main(void);

static void elf_read(void)
{
    FILE *f = fopen("/proc/self/exe", "rb");
    unsigned char eh[64], *sh = 0, *st = 0, *str = 0;
    u64 shoff, symoff = 0, symsize = 0, stroff = 0, strsize = 0, base = 0, k;
    unsigned shnum, i;
    nesyms = 0;
    if (!f)
        return;
    if (fread(eh, 1, 64, f) != 64 || memcmp(eh, "\177ELF\2\1", 6))
        goto out;
    shoff = rd(eh + 0x28, 8);
    shnum = (unsigned)rd(eh + 0x3c, 2);
    sh = (unsigned char *)xrealloc(0, (size_t)shnum * 64);
    if (fseek(f, (long)shoff, SEEK_SET) || fread(sh, 64, shnum, f) != shnum)
        goto out;
    for (i = 0; i < shnum; i++)
        if (rd(sh + i * 64 + 4, 4) == 2) { /* SHT_SYMTAB */
            unsigned link = (unsigned)rd(sh + i * 64 + 0x28, 4);
            symoff = rd(sh + i * 64 + 0x18, 8);
            symsize = rd(sh + i * 64 + 0x20, 8);
            if (link < shnum) {
                stroff = rd(sh + link * 64 + 0x18, 8);
                strsize = rd(sh + link * 64 + 0x20, 8);
            }
        }
    if (!symsize || !strsize)
        goto out;
    st = (unsigned char *)xrealloc(0, (size_t)symsize);
    str = (unsigned char *)xrealloc(0, (size_t)strsize + 1);
    if (fseek(f, (long)symoff, SEEK_SET) || fread(st, 1, (size_t)symsize, f) != symsize)
        goto out;
    if (fseek(f, (long)stroff, SEEK_SET) || fread(str, 1, (size_t)strsize, f) != strsize)
        goto out;
    str[strsize] = 0;
    for (k = 0; k + 24 <= symsize; k += 24) {
        u64 nm = rd(st + k, 4);
        /* (where the program was loaded: by main, whose name is the same however this library was built) */
        if (nm < strsize && strcmp((char *)str + nm, "main") == 0 && (st[k + 4] & 15) == 2 && rd(st + k + 6, 2))
            base = (u64)(size_t)(void *)main - rd(st + k + 8, 8);
    }
    esyms = xrealloc(0, (size_t)(symsize / 24 + 1) * sizeof *esyms);
    for (k = 0; k + 24 <= symsize; k += 24)
        if ((st[k + 4] & 15) == 1 && rd(st + k + 16, 8)) { /* STT_OBJECT with a size */
            esyms[nesyms].value = rd(st + k + 8, 8) + base;
            esyms[nesyms++].size = rd(st + k + 16, 8);
        }
out:
    free(sh);
    free(st);
    free(str);
    fclose(f);
}

static size_t elf_size(const char *host)
{
    long i;
    if (nesyms < 0)
        elf_read();
    for (i = 0; i < nesyms; i++)
        if (esyms[i].value == (u64)(size_t)host)
            return (size_t)esyms[i].size;
    return 0;
}

/* ---- reading a module's declarations ---- */

/* The name that a line declaring a function gives it: p is after ".func" or ".entry". */
static const char *func_name(const char *p, int *len)
{
    const char *q;
    while (*p == ' ')
        p++;
    if (*p == '(') {
        while (*p && *p != ')' && *p != '\n')
            p++;
        if (*p == ')')
            p++;
        while (*p == ' ')
            p++;
    }
    for (q = p; isid((unsigned char)*q); q++)
        ;
    *len = (int)(q - p);
    return p;
}

static int starts(const char *p, const char *s) { return strncmp(p, s, strlen(s)) == 0; }

static void *host_of(struct __mcuda_module *m, const char *name, int len)
{
    const struct __mcuda_sym *y;
    for (y = m->syms; y && y->name; y++)
        if ((int)strlen(y->name) == len && memcmp(y->name, name, (size_t)len) == 0)
            return y->addr;
    return 0;
}

static int glob_get(int mod, const char *name, int len, char *host, size_t size, unsigned align, int cnst)
{
    int i, clash = 0;
    for (i = 0; i < nglobs; i++) {
        if (globs[i].host == host) {
            if (size > globs[i].size)
                globs[i].size = size;
            if (align > globs[i].align)
                globs[i].align = align;
            globs[i].cnst |= cnst;
            return i;
        }
        if ((int)strlen(globs[i].name) == len && memcmp(globs[i].name, name, (size_t)len) == 0)
            clash = 1;
    }
    if (nglobs == capglobs) {
        capglobs = capglobs ? 2 * capglobs : 64;
        globs = (Glob *)xrealloc(globs, (size_t)capglobs * sizeof *globs);
    }
    memset(&globs[nglobs], 0, sizeof *globs);
    globs[nglobs].name = xstrndup(name, (size_t)len);
    if (clash) {
        globs[nglobs].devname = (char *)xrealloc(0, (size_t)len + 32);
        sprintf(globs[nglobs].devname, "%s__g%d", globs[nglobs].name, nglobs);
    } else {
        globs[nglobs].devname = globs[nglobs].name;
    }
    globs[nglobs].host = host;
    globs[nglobs].size = size;
    globs[nglobs].align = align;
    globs[nglobs].mod = mod;
    globs[nglobs].cnst = cnst;
    return nglobs++;
}

/* The declarations of module i: all its lines up to the first function body. */
static void scan(int i)
{
    Mod *M = &mods[i];
    const char *p = M->m->ptx, *e, *q;
    int len, capext = 0, capglob = 0, k;
    if (!p)
        p = "";
    for (; *p; p = *e ? e + 1 : e) {
        const char *l = p;
        int ext = 0;
        e = strchr(p, '\n');
        if (!e)
            e = p + strlen(p);
        if (*l != '.')
            continue;
        for (;;) {
            if (starts(l, ".extern ")) {
                ext = 1;
                l += 8;
            } else if (starts(l, ".visible "))
                l += 9;
            else if (starts(l, ".weak "))
                l += 6;
            else
                break;
        }
        if (starts(l, ".func") || starts(l, ".entry")) {
            int entry = l[1] == 'e';
            if (e == p || e[-1] != ';')
                break; /* a body: the declarations are over */
            q = func_name(l + (entry ? 6 : 5), &len);
            if (ext) {
                if (len > 8 && memcmp(q, "__mcuda_", 8) == 0) {
                    if (M->next == capext) {
                        capext = capext ? 2 * capext : 16;
                        M->ext = (char **)xrealloc(M->ext, (size_t)capext * sizeof *M->ext);
                    }
                    M->ext[M->next++] = xstrndup(q + 8, (size_t)len - 8);
                }
            } else if (!entry) {
                if (ndefs == capdefs) {
                    capdefs = capdefs ? 2 * capdefs : 1024;
                    defs = (Def *)xrealloc(defs, (size_t)capdefs * sizeof *defs);
                }
                defs[ndefs].name = q;
                defs[ndefs].len = len;
                defs[ndefs++].mod = i;
            } else {
                /* a kernel: another unit may launch it by name */
                if (nkdefs == capkdefs) {
                    capkdefs = capkdefs ? 2 * capkdefs : 1024;
                    kdefs = (Def *)xrealloc(kdefs, (size_t)capkdefs * sizeof *kdefs);
                }
                kdefs[nkdefs].name = q;
                kdefs[nkdefs].len = len;
                kdefs[nkdefs++].mod = i;
            }
        } else if (ext && (starts(l, ".global") || starts(l, ".const"))) {
            /* .extern .global .align A .b8 name[size]; (.const: __constant__) */
            int cnst = l[1] == 'c';
            unsigned align = 0;
            size_t size = 0;
            char *host;
            q = strstr(l, ".align ");
            if (q && q < e)
                align = (unsigned)strtoul(q + 7, 0, 10);
            for (q = e; q > l && *q != '['; q--)
                ;
            if (*q == '[')
                size = (size_t)strtoul(q + 1, 0, 10);
            for (l = q; l > p && isid((unsigned char)l[-1]); l--)
                ;
            len = (int)(q - l);
            host = (char *)host_of(M->m, l, len);
            if (!host) {
                fprintf(stderr, "mcuda: %s: device global %.*s has no host object\n", M->m->name ? M->m->name : "?", len, l);
                continue;
            }
            if (!size)
                size = elf_size(host);
            if (!size) {
                fprintf(stderr, "mcuda: %s: the size of device global %.*s is not known\n", M->m->name ? M->m->name : "?", len, l);
                continue;
            }
            if (align < 16)
                align = 16;
            if (M->nglob == capglob) {
                capglob = capglob ? 2 * capglob : 8;
                M->glob = (int *)xrealloc(M->glob, (size_t)capglob * sizeof *M->glob);
                M->globname = (char **)xrealloc(M->globname, (size_t)capglob * sizeof *M->globname);
            }
            M->globname[M->nglob] = xstrndup(l, (size_t)len);
            M->glob[M->nglob++] = glob_get(i, l, len, host, size, align, cnst);
        }
    }
    M->body = p;
}

/* Takes in the modules that were announced since the last time. Called with the lock held. */
static void take(void)
{
    int first = nmods, i, k, d;
    if (!section_done) {
        struct __mcuda_module **p = __start_mcuda_modules;
        section_done = 1;
        hw_unlock();
        for (; p && p < __stop_mcuda_modules; p++)
            __mcuda_register(*p);
        hw_lock();
    }
    if (!npending)
        return;
    for (i = 0; i < npending; i++) {
        if (nmods == capmods) {
            capmods = capmods ? 2 * capmods : 64;
            mods = (Mod *)xrealloc(mods, (size_t)capmods * sizeof *mods);
        }
        memset(&mods[nmods], 0, sizeof *mods);
        mods[nmods].m = pending[i];
        pending[i]->handle = 0;
        if (mcuda_packed(pending[i]->ptx)) {
            /* packed by mcc: its declarations now (scan reads them), the bodies when index_mod first wants them; the buffer is
               malloc'd whole, but its pages are only touched as far as the text is written */
            const char *pk = pending[i]->ptx;
            char *t = (char *)malloc((size_t)mcuda_pack_n(pk) + 8);
            if (!t || mcuda_unpack_prologue(pk, t)) {
                fprintf(stderr, "mcudahw: %s: damaged packed PTX: the unit has no device code\n", pending[i]->name ? pending[i]->name : "module");
                free(t);
                t = 0, pk = 0;
            }
            pending[i]->ptx = t;
            mods[nmods].packed = pk;
        }
        nmods++;
    }
    npending = 0;
    for (i = first; i < nmods; i++)
        scan(i);
    for (i = first; i < nmods; i++) {
        Mod *M = &mods[i];
        M->extdef = (int *)xrealloc(0, (size_t)(M->next + 1) * sizeof *M->extdef);
        for (k = 0; k < M->next; k++) {
            int len = (int)strlen(M->ext[k]);
            M->extdef[k] = -1;
            for (d = 0; d < ndefs; d++)
                if (defs[d].len == len && defs[d].mod != i && memcmp(defs[d].name, M->ext[k], (size_t)len) == 0) {
                    M->extdef[k] = defs[d].mod;
                    break;
                }
        }
    }
    for (i = 0; i < nmods; i++)
        mods[i].m->handle = &mods[i]; /* (the table may have moved) */
}

/* ---- the text of a module as the linker gets it ---- */

static void put(Str *s, const char *p, size_t n)
{
    if (s->len + n + 1 > s->cap) {
        s->cap = 2 * s->cap + n + 256;
        s->p = (char *)xrealloc(s->p, s->cap);
    }
    memcpy(s->p + s->len, p, n);
    s->len += n;
    s->p[s->len] = 0;
}

static void puts_(Str *s, const char *p) { put(s, p, strlen(p)); }

/* The text t with other names for what other modules define: from[k] becomes to[k], and the functions
   vis[] are made visible to the other modules. 0 if nothing changes. */
static char *rewrite(const char *t, char **from, char **to, int n, char **vis, int nvis)
{
    const char *p, *q;
    Str s;
    int k, len;
    if (!n && !nvis)
        return 0;
    memset(&s, 0, sizeof s);
    for (p = t; *p;) {
        if ((p == t || p[-1] == '\n') && nvis && starts(p, ".func")) {
            q = func_name(p + 5, &len);
            for (k = 0; k < nvis; k++)
                if ((int)strlen(vis[k]) == len && memcmp(vis[k], q, (size_t)len) == 0) {
                    puts_(&s, ".visible ");
                    break;
                }
        }
        if (isid((unsigned char)*p) && (p == t || (!isid((unsigned char)p[-1]) && p[-1] != '%'))) {
            for (q = p; isid((unsigned char)*q); q++)
                ;
            len = (int)(q - p);
            for (k = 0; k < n; k++)
                if (from[k][0] == *p && (int)strlen(from[k]) == len && memcmp(from[k], p, (size_t)len) == 0)
                    break;
            if (k < n)
                puts_(&s, to[k]);
            else
                put(&s, p, (size_t)len);
            p = q;
        } else {
            for (q = p + 1; *q && !isid((unsigned char)*q) && *q != '\n'; q++)
                ;
            if (*q == '\n')
                q++;
            put(&s, p, (size_t)(q - p));
            p = q;
        }
    }
    return s.p;
}

/* ---- the cache of linked modules ---- */

static u64 fnv(u64 h, const char *p, size_t n)
{
    while (n--)
        h = (h ^ (unsigned char)*p++) * 1099511628211ULL;
    return h;
}

static int cache_path(char *out, size_t cap, u64 h1, u64 h2)
{
    const char *d = getenv("MCUDA_CACHE"), *home = getenv("HOME");
    char dir[900];
    if (d && !d[0])
        return 0; /* MCUDA_CACHE= turns it off */
    if (d) {
        if (strlen(d) > 800)
            return 0;
        strcpy(dir, d);
    } else {
        if (!home || strlen(home) > 800)
            return 0;
        sprintf(dir, "%s/.cache", home);
        mkdir(dir, 0777);
        strcat(dir, "/mcudahw");
    }
    mkdir(dir, 0777);
    if (strlen(dir) + 64 > cap)
        return 0;
    sprintf(out, "%s/%016llx%016llx.cubin", dir, h1, h2);
    return 1;
}

static void *cache_read(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    long n;
    void *p = 0;
    if (!f)
        return 0;
    if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) > 0 && fseek(f, 0, SEEK_SET) == 0) {
        p = xrealloc(0, (size_t)n);
        if (fread(p, 1, (size_t)n, f) != (size_t)n) {
            free(p);
            p = 0;
        }
        *size = (size_t)n;
    }
    fclose(f);
    return p;
}

static void cache_write(const char *path, const void *p, size_t n)
{
    char tmp[1200];
    FILE *f;
    sprintf(tmp, "%s.%ld", path, (long)getpid());
    f = fopen(tmp, "wb");
    if (!f)
        return;
    if (fwrite(p, 1, n, f) == n && fclose(f) == 0)
        rename(tmp, path);
    else
        remove(tmp);
}

/* One process at a time compiles a given text: a parallel cold test suite started the same 20-90 s kernels in every test
   process at once. The first takes PATH.lock, the others wait on it and then find the code in the cache. (The lock file
   goes once the code is there: who comes later reads the cache first; who waited on the old file looks again after it.)
   -1: no lock (no file system lock here), which compiles as before. */
static int cache_lock(const char *path)
{
    char lk[1200];
    int fd;
    sprintf(lk, "%s.lock", path);
    fd = open(lk, O_RDWR | O_CREAT, 0666);
    if (fd < 0)
        return -1;
    while (flock(fd, LOCK_EX) != 0)
        if (errno != EINTR) {
            close(fd);
            return -1;
        }
    return fd;
}

static void cache_unlock(const char *path, int fd)
{
    char lk[1200];
    if (fd < 0)
        return;
    sprintf(lk, "%s.lock", path);
    unlink(lk);
    close(fd);
}

/* ---- loading a group ---- */

static const struct HwLibPiece *lib_find(const char *name)
{
    int lo = 0, hi = hw_nlib - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2, c = strcmp(hw_lib[mid].name, name);
        if (c == 0)
            return &hw_lib[mid];
        if (c < 0)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return 0;
}

/* ---- inlining ----
   A call from compiled device code into the device library costs more than most of the functions do: the
   linker does not inline across modules. So the small ones are put into their callers here, in the text.
   The compiler writes every call as a block,
        {  .param .T param0;  st.param.T [param0+0], ARG;  ...  .param .T retval0;
           call.uni (retval0), NAME, (param0, ...);  ld.param.T DST, [retval0+0];  }
   and a function of the library reads its parameters with ld.param and returns with st.param and ret. A block
   that calls a piece which is a leaf (it uses no other piece, no stack and no thread registers) becomes a
   block holding the piece's body with its registers and labels under names of their own, the parameters and
   the result moved between registers, and each ret a jump to the block's end.
   MCUDA_INLINE=N: pieces of at most N bytes of PTX (default 8000; 0: none). */

static long inline_limit(void)
{
    static long lim = -1;
    if (lim < 0) {
        const char *v = getenv("MCUDA_INLINE");
        lim = v && v[0] ? atol(v) : 8000;
        if (lim < 0)
            lim = 0;
    }
    return lim;
}

static int movable(const char *t, size_t n)
{
    static const char *const ok[] = {"f32", "f64", "b32", "b64", "u32", "s32", "u64", "s64", 0};
    int i;
    for (i = 0; ok[i]; i++)
        if (strlen(ok[i]) == n && memcmp(ok[i], t, n) == 0)
            return 1;
    return 0;
}

/* 1: the piece can be put into its callers */
static int inlinable(const struct HwLibPiece *pc)
{
    const char *p, *e;
    if (pc->deps[0] || !starts(pc->text, ".func") || (long)strlen(pc->text) > inline_limit())
        return 0;
    if (strstr(pc->text, ".local") || strstr(pc->text, "%SP") || strstr(pc->text, "tid.") || strstr(pc->text, "call") ||
        strstr(pc->text, ".param .align"))
        return 0;
    for (p = pc->text; (p = strstr(p, ".param.")) != 0; p += 7) {
        for (e = p + 7; isid((unsigned char)*e); e++)
            ;
        if (!movable(p + 7, (size_t)(e - (p + 7))))
            return 0;
    }
    return 1;
}

/* a line of the piece with every register under the instance's name */
static void put_renamed(Str *o, const char *l, const char *e, const char *tag)
{
    const char *p;
    for (p = l; p < e; p++) {
        put(o, p, 1);
        if (*p == '%')
            puts_(o, tag);
    }
}

#define MAXARG 16
/* the body of the piece for the arguments args[0..nargs-1] and the result register dst (0: not wanted) */
static int put_inline(Str *o, const struct HwLibPiece *pc, char args[][64], int nargs, const char *dst, unsigned long id)
{
    const char *l = strstr(pc->text, "\n{\n"), *e, *q, *t;
    char tag[32], lab[32];
    if (!l)
        return 0;
    sprintf(tag, "i%lu_", id);
    sprintf(lab, "LI%lu_", id);
    puts_(o, "\t{\n");
    for (l += 3; *l && !(l[0] == '}' && l[1] == '\n'); l = e + 1) {
        e = strchr(l, '\n');
        if (!e)
            return 0;
        if (l[0] != '\t') {
            /* a label */
            puts_(o, lab);
            put(o, l, (size_t)(e - l) + 1);
        } else if (starts(l, "\tld.param.")) {
            int k;
            q = strstr(l, "_param_");
            for (t = l + 10; isid((unsigned char)*t); t++)
                ;
            while (q && q < e && strstr(q + 1, "_param_") && strstr(q + 1, "_param_") < e)
                q = strstr(q + 1, "_param_");
            if (!q || q > e)
                return 0;
            k = atoi(q + 7);
            if (k < 0 || k >= nargs)
                return 0;
            puts_(o, "\tmov.");
            put(o, l + 10, (size_t)(t - (l + 10)));
            for (q = t; q < e && *q != ','; q++)
                ;
            put_renamed(o, t, q, tag);
            puts_(o, ", ");
            puts_(o, args[k]);
            puts_(o, ";\n");
        } else if (starts(l, "\tst.param.")) {
            for (t = l + 10; isid((unsigned char)*t); t++)
                ;
            q = strstr(l, "], ");
            if (!q || q > e)
                return 0;
            if (dst) {
                puts_(o, "\tmov.");
                put(o, l + 10, (size_t)(t - (l + 10)));
                puts_(o, " ");
                puts_(o, dst);
                puts_(o, ", ");
                put_renamed(o, q + 3, e + 1, tag);
            }
        } else if (starts(l, "\tret;")) {
            puts_(o, "\tbra.uni ");
            puts_(o, lab);
            puts_(o, "end;\n");
        } else if ((q = strstr(l, "bra")) != 0 && q < e) {
            /* [@[!]%p] bra[.uni] LABEL; */
            for (t = e; t > l && t[-1] != ' '; t--)
                ;
            put_renamed(o, l, t, tag);
            puts_(o, lab);
            put(o, t, (size_t)(e - t) + 1);
        } else
            put_renamed(o, l, e + 1, tag);
    }
    puts_(o, lab);
    puts_(o, "end:\n\t}\n");
    return 1;
}

/* the text with the calls of small library functions replaced by their bodies; 0: there are none */
static char *inline_calls(const char *text)
{
    static unsigned long serial;
    Str o;
    const char *p = text, *l, *e, *blk, *copied = text;
    int did = 0;
    if (!inline_limit() || !strstr(text, "__mcuda_"))
        return 0;
    memset(&o, 0, sizeof o);
    while ((blk = strstr(p, "\n\t{\n")) != 0) {
        char args[MAXARG][64], dst[64], name[128];
        int nargs = 0, have_dst = 0, ok = 1, called = 0, n;
        const struct HwLibPiece *pc;
        blk++;
        for (l = blk + 3; ok && !starts(l, "\t}\n"); l = e + 1) {
            e = strchr(l, '\n');
            if (!e) {
                ok = 0;
                break;
            }
            if (starts(l, "\t.param .") && !starts(l, "\t.param .align"))
                continue;
            if (starts(l, "\tst.param.") && !called) {
                const char *a = strstr(l, "+0], "), *b = strstr(l, "[param");
                if (!a || a > e || !b || b > a || atoi(b + 6) != nargs || nargs == MAXARG || e - (a + 5) - 1 >= 64 || e[-1] != ';') {
                    ok = 0;
                    break;
                }
                memcpy(args[nargs], a + 5, (size_t)(e - (a + 5)) - 1);
                args[nargs++][(e - (a + 5)) - 1] = 0;
            } else if (starts(l, "\tcall.uni ") && !called) {
                const char *a = l + 10, *b;
                if (*a == '(') {
                    a = strstr(a, "), ");
                    if (!a || a > e) {
                        ok = 0;
                        break;
                    }
                    a += 3;
                }
                for (b = a; isid((unsigned char)*b); b++)
                    ;
                if (b - a >= (long)sizeof name || *b != ',') {
                    ok = 0;
                    break;
                }
                memcpy(name, a, (size_t)(b - a));
                name[b - a] = 0;
                called = 1;
            } else if (starts(l, "\tld.param.") && called && !have_dst) {
                const char *a, *b;
                for (a = l + 10; isid((unsigned char)*a); a++)
                    ;
                b = strstr(a, ", [retval0+0];");
                if (*a != ' ' || !b || b > e || b - (a + 1) >= 64) {
                    ok = 0;
                    break;
                }
                memcpy(dst, a + 1, (size_t)(b - (a + 1)));
                dst[b - (a + 1)] = 0;
                have_dst = 1;
            } else
                ok = 0;
        }
        if (!ok || !called || !starts(name, "__mcuda_") || (pc = lib_find(name)) == 0 || !inlinable(pc)) {
            p = blk + 2;
            continue;
        }
        /* (the number of parameters must be the piece's) */
        n = 0;
        for (l = strstr(pc->text, "\n{\n"); l && (l = strstr(l, "\tld.param.")) != 0; l += 10)
            n++;
        if (n != nargs) {
            p = blk + 2;
            continue;
        }
        put(&o, copied, (size_t)(blk - copied));
        e = strstr(blk, "\t}\n") + 3;
        if (!put_inline(&o, pc, args, nargs, have_dst ? dst : 0, ++serial)) {
            free(o.p);
            return 0;
        }
        copied = e;
        p = e - 1;
        did = 1;
    }
    if (!did) {
        free(o.p);
        return 0;
    }
    puts_(&o, copied);
    return o.p;
}

/* MCUDA_DRIVER=nvrm: no driver's vprintf. A call appends a record to a buffer of pinned host memory at a fixed
   address (nvrm/nvrm.h: NVRM_PRINTF_VA; the first 64 bytes: the next free offset, the capacity), which nv.c
   prints after a synchronisation: a record is its length (written last), 0, the format's address, the arguments. */
static int nvrm_printf(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("MCUDA_DRIVER");
        v = e && !strcmp(e, "nvrm");
    }
    return v;
}
static const char nvprintf_ptx[] =
    ".func (.param .b32 r) __mcuda_nvprintf(.param .b64 f, .param .b64 a, .param .b32 n)\n{\n"
    "\t.reg .b64 %x<12>;\n\t.reg .b32 %y<8>;\n\t.reg .pred %q<3>;\n"
    "\tld.param.u64 %x1, [f];\n\tld.param.u64 %x2, [a];\n\tld.param.u32 %y1, [n];\n"
    "\tadd.u32 %y2, %y1, 23;\n\tand.b32 %y2, %y2, -8;\n\tcvt.u64.u32 %x4, %y2;\n"
    "\tmov.u64 %x3, 64424509440;\n" /* NVRM_PRINTF_VA */
    "\tatom.global.add.u64 %x5, [%x3], %x4;\n\tld.global.u64 %x6, [%x3+8];\n"
    "\tadd.u64 %x7, %x5, %x4;\n\tsetp.gt.u64 %q1, %x7, %x6;\n\t@%q1 bra $NVP_done;\n"
    "\tadd.u64 %x8, %x3, 64;\n\tadd.u64 %x8, %x8, %x5;\n"
    "\tst.global.u64 [%x8+8], %x1;\n\tmov.u32 %y3, 0;\n"
    "$NVP_loop:\n\tsetp.ge.u32 %q2, %y3, %y1;\n\t@%q2 bra $NVP_end;\n"
    "\tcvt.u64.u32 %x9, %y3;\n\tadd.u64 %x10, %x2, %x9;\n\tld.u32 %y4, [%x10];\n"
    "\tadd.u64 %x11, %x8, %x9;\n\tst.global.u32 [%x11+16], %y4;\n\tadd.u32 %y3, %y3, 4;\n\tbra $NVP_loop;\n"
    "$NVP_end:\n\tmembar.sys;\n\tst.global.u32 [%x8], %y2;\n"
    "$NVP_done:\n\tmov.u32 %y5, 0;\n\tst.param.b32 [r], %y5;\n\tret;\n}\n";

/* ---- printf ----
   The compiler calls __mcuda_printf with the arguments as they are after C's promotions. The driver has
   vprintf(format, arguments), the arguments in memory laid out as the members of a record are. Each call
   block becomes that. 0: the text has none. */
static char *printf_calls(const char *text)
{
    static unsigned long serial;
    static const char decl[] = ".extern .func (.param .b32 func_retval0) __mcuda_printf ";
    Str o;
    const char *p = text, *l, *e, *blk, *copied = text, *d;
    char num[32];
    if (!strstr(text, "__mcuda_printf"))
        return 0;
    memset(&o, 0, sizeof o);
    d = strstr(text, decl);
    if (d && (d == text || d[-1] == '\n') && (e = strchr(d, '\n')) != 0) {
        put(&o, text, (size_t)(d - text));
        if (nvrm_printf())
            puts_(&o, nvprintf_ptx);
        else
            puts_(&o, ".extern .func (.param .b32 func_retval0) vprintf (.param .b64 vprintf_param_0, .param .b64 vprintf_param_1);\n");
        copied = p = e + 1;
    }
    while ((blk = strstr(p, "\n\t{\n")) != 0) {
        const char *reg[64], *rege[64], *ty[64], *end, *call = 0, *ret = 0;
        unsigned long off = 0, offs[64];
        int n = 0, k, ok = 1;
        blk++;
        end = strstr(blk, "\n\t}\n");
        if (!end)
            break;
        for (l = blk + 3; l < end + 1; l = e + 1) {
            e = strchr(l, '\n');
            if (starts(l, "\tst.param.") && !call) {
                const char *a = strstr(l, "+0], ");
                unsigned long w;
                if (!a || a > e || n == 64 || e[-1] != ';') {
                    ok = 0;
                    break;
                }
                ty[n] = l + 10;
                w = starts(ty[n], "b64") || starts(ty[n], "f64") || starts(ty[n], "u64") || starts(ty[n], "s64") ? 8 : 4;
                reg[n] = a + 5;
                rege[n] = e - 1;
                if (n) {
                    off = (off + w - 1) & ~(w - 1);
                    offs[n] = off;
                    off += w;
                }
                n++;
            } else if (starts(l, "\tcall.uni ")) {
                const char *a = strstr(l, "__mcuda_printf, (");
                if (a && a < e)
                    call = l;
                else
                    ok = 0;
            } else if (starts(l, "\tld.param.") && call)
                ret = l;
        }
        if (!ok || !call || !n) {
            p = blk;
            continue;
        }
        sprintf(num, "%lu", ++serial);
        put(&o, copied, (size_t)(blk - copied));
        puts_(&o, "\t{\n\t.local .align 8 .b8 __mcuda_pf");
        puts_(&o, num);
        sprintf(num, "[%lu];\n", off ? (off + 7) & ~7ul : 8ul);
        puts_(&o, num);
        sprintf(num, "%lu", serial);
        puts_(&o, "\t.reg .b64 %pf");
        puts_(&o, num);
        puts_(&o, ";\n\tmov.u64 %pf");
        puts_(&o, num);
        puts_(&o, ", __mcuda_pf");
        puts_(&o, num);
        puts_(&o, ";\n\tcvta.local.u64 %pf");
        puts_(&o, num);
        puts_(&o, ", %pf");
        puts_(&o, num);
        puts_(&o, ";\n");
        for (k = 1; k < n; k++) {
            char at[48];
            puts_(&o, "\tst.");
            put(&o, ty[k], 3);
            sprintf(at, " [%%pf%s+%lu], ", num, offs[k]);
            puts_(&o, at);
            put(&o, reg[k], (size_t)(rege[k] - reg[k]));
            puts_(&o, ";\n");
        }
        puts_(&o, "\t.param .b64 param0;\n\tst.param.b64 [param0+0], ");
        put(&o, reg[0], (size_t)(rege[0] - reg[0]));
        puts_(&o, ";\n\t.param .b64 param1;\n\tst.param.b64 [param1+0], %pf");
        puts_(&o, num);
        if (nvrm_printf()) { /* (the record's size too: the buffer takes a copy) */
            char sz[96];
            sprintf(sz, ";\n\t.param .b32 param2;\n\tst.param.b32 [param2+0], %lu", off);
            puts_(&o, sz);
            puts_(&o, ";\n\t.param .b32 retval0;\n\tcall.uni (retval0), __mcuda_nvprintf, (param0, param1, param2);\n");
        } else
            puts_(&o, ";\n\t.param .b32 retval0;\n\tcall.uni (retval0), vprintf, (param0, param1);\n");
        if (ret)
            put(&o, ret, (size_t)(strchr(ret, '\n') + 1 - ret));
        puts_(&o, "\t}\n");
        copied = end + 4;
        p = end + 3;
    }
    puts_(&o, copied);
    return o.p;
}

/* ---- locals ----
   The compiler keeps a local whose address is taken in the function's memory (__local_depot), and a value
   seen as another type (__float_as_uint) goes through such a place. Memory is slow on the device. Two
   repairs of a function's text:
   - a store followed at once by the load of the same place and size is a move between the two registers;
   - if every address the function makes from its stack pointer is a constant offset used only to load and
     store whole 4 or 8 byte values there, each such place that no other access overlaps becomes a register.
   MCUDA_LOCALS=0: neither. 0: nothing to do. */
typedef struct {
    const char *p, *e; /* the line, without its newline */
    int kind;          /* 1: a load, 2: a store, of w bytes, the other operand x..xe, the address a..ae */
    int w;
    const char *x, *xe, *a, *ae;
    long slot;         /* the place it reads or writes, or -1 */
    int fwd;           /* a load that takes the register of the store before it */
} LLine;

typedef struct {
    long off;
    int w;    /* 4, 8; 0: stays in memory */
    int maxw; /* the widest access */
} LSlot;

static int locals_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("MCUDA_LOCALS");
        on = !(v && v[0] == '0');
    }
    return on;
}

static int isdig(int c) { return c >= '0' && c <= '9'; }
static unsigned long locals_slots, locals_fwds; /* what was done, for MCUDA_VERBOSE */

/* the bytes of a register of the compiler's by its name: %r1 %f1 are 4, %rd1 %fd1 are 8; 0: something else */
static int reg_bytes(const char *r, const char *e)
{
    const char *q;
    if (e - r < 3 || r[0] != '%' || (r[1] != 'r' && r[1] != 'f'))
        return 0;
    q = r + 2;
    if (*q == 'd')
        q++;
    if (q == e)
        return 0;
    for (; q < e; q++)
        if (!isdig(*q))
            return 0;
    return r[2] == 'd' ? 8 : 4;
}

/* the line as a plain load or store: "ld.T X, [A];" or "st.T [A], X;" */
static void laccess(LLine *L)
{
    const char *l = L->p, *e = L->e, *t, *q;
    L->kind = 0;
    L->slot = -1;
    L->fwd = 0;
    if (e - l < 12 || l[0] != '\t' || e[-1] != ';' || l[3] != '.' || !((l[1] == 'l' && l[2] == 'd') || (l[1] == 's' && l[2] == 't')))
        return;
    t = l + 4;
    if (!(t[0] == 'f' || t[0] == 'u' || t[0] == 's' || t[0] == 'b') || t[3] != ' ')
        return;
    if (t[1] == '3' && t[2] == '2')
        L->w = 4;
    else if (t[1] == '6' && t[2] == '4')
        L->w = 8;
    else
        return;
    q = t + 4;
    if (l[1] == 'l') {
        L->x = q;
        while (q < e && *q != ',')
            q++;
        L->xe = q;
        if (e - q < 6 || q[1] != ' ' || q[2] != '[' || e[-2] != ']')
            return;
        L->a = q + 3;
        L->ae = e - 2;
        L->kind = 1;
    } else {
        if (*q != '[')
            return;
        L->a = ++q;
        while (q < e && *q != ']')
            q++;
        L->ae = q;
        if (e - q < 5 || q[1] != ',' || q[2] != ' ')
            return;
        L->x = q + 3;
        L->xe = e - 1;
        L->kind = 2;
    }
    for (q = L->a; q < L->ae; q++)
        if (*q == '+' || *q == ' ' || *q == ',')
            L->kind = 0;
    for (q = L->x; q < L->xe; q++)
        if (*q == ' ' || *q == ',' || *q == '[')
            L->kind = 0;
}

/* a constant operand of a store as a move takes it: 0f and 0d are floats by their bits */
static int lconst(const char *x, const char *xe, int w, char *out)
{
    const char *q = x;
    size_t n = (size_t)(xe - x);
    if (n >= 60 || !n)
        return 0;
    if (n == (size_t)(2 + 2 * w) && x[0] == '0' && (x[1] == (w == 4 ? 'f' : 'd') || x[1] == (w == 4 ? 'F' : 'D'))) {
        memcpy(out, x, n);
        out[1] = 'x';
        out[n] = 0;
        return 1;
    }
    if (*q == '-')
        q++;
    if (q == xe)
        return 0;
    for (; q < xe; q++)
        if (!isdig(*q))
            return 0;
    memcpy(out, x, n);
    out[n] = 0;
    return 1;
}

/* one function: its lines b..e (after the "{" line, before the "}" line) written to o; 1 if changed */
static int locals_fn(Str *o, const char *b, const char *e)
{
    LLine *L = 0;
    LSlot *S = 0;
    long *regslot = 0; /* by the number of an %rd register: its place + 1; 0: not an address of the stack */
    long nl = 0, capl = 0, ns = 0, caps = 0, nreg = 0, i, k;
    int escape = 0, depot = 0, changed = 0;
    const char *p, *q;
    char buf[160];
    for (p = b; p < e; p = q + 1) {
        q = memchr(p, '\n', (size_t)(e - p));
        if (!q)
            q = e;
        if (nl == capl) {
            capl = capl ? 2 * capl : 256;
            L = (LLine *)xrealloc(L, (size_t)capl * sizeof *L);
        }
        L[nl].p = p;
        L[nl].e = q;
        laccess(&L[nl]);
        nl++;
    }
    /* the addresses made from the stack pointer */
    for (i = 0; i < nl; i++) {
        const char *l = L[i].p, *le = L[i].e;
        long n, off;
        if (starts(l, "\t.local ") && le - l > 21 && strstr(l, "__local_depot") && strstr(l, "__local_depot") < le)
            depot = 1;
        if (!(starts(l, "\tadd.u64 %rd") || starts(l, "\tadd.s64 %rd")))
            continue;
        p = l + 12;
        if (!isdig(*p))
            continue;
        n = strtol(p, (char **)&p, 10);
        if (!starts(p, ", %SP, "))
            continue;
        p += 7;
        if (!isdig(*p)) {
            escape = 1;
            continue;
        }
        off = strtol(p, (char **)&p, 10);
        if (p != le - 1 || *p != ';' || n < 0 || n > 1000000) {
            escape = 1;
            continue;
        }
        if (n >= nreg) {
            regslot = (long *)xrealloc(regslot, (size_t)(n + 64) * sizeof *regslot);
            memset(regslot + nreg, 0, (size_t)(n + 64 - nreg) * sizeof *regslot);
            nreg = n + 64;
        }
        if (regslot[n])
            escape = 1;
        for (k = 0; k < ns && S[k].off != off; k++)
            ;
        if (k == ns) {
            if (ns == caps) {
                caps = caps ? 2 * caps : 64;
                S = (LSlot *)xrealloc(S, (size_t)caps * sizeof *S);
            }
            S[ns].off = off;
            S[ns].maxw = 1;
            S[ns++].w = -1;
        }
        regslot[n] = k + 1;
        L[i].kind = 3; /* the definition */
    }
    /* every other use of the stack pointer or of such an address */
    for (i = 0; depot && !escape && i < nl; i++) {
        const char *l = L[i].p, *le = L[i].e;
        if (L[i].kind == 3)
            continue;
        for (p = l; p < le && (p = memchr(p, '%', (size_t)(le - p))) != 0; p++) {
            if (p[1] == 'S' && p[2] == 'P') {
                if (!(starts(l, "\tcvta.local.u64 %SP, %SPL;") || starts(l, "\tmov.u64 %SPL, __local_depot;") || starts(l, "\t.reg .b64 %SP")))
                    escape = 1;
            } else if (p[1] == 'r' && p[2] == 'd' && isdig(p[3])) {
                long n = strtol(p + 3, (char **)&q, 10);
                if (n < nreg && regslot[n]) {
                    LSlot *s = &S[regslot[n] - 1];
                    int ok = L[i].kind && p == L[i].a && q == L[i].ae;
                    if (!ok) {
                        escape = 1;
                        break;
                    }
                    L[i].slot = regslot[n] - 1;
                    if (L[i].w > s->maxw)
                        s->maxw = L[i].w;
                    if (reg_bytes(L[i].x, L[i].xe) != L[i].w && !(L[i].kind == 2 && lconst(L[i].x, L[i].xe, L[i].w, buf)))
                        s->w = 0;
                    else if (s->w < 0)
                        s->w = L[i].w;
                    else if (s->w != L[i].w)
                        s->w = 0;
                }
            }
        }
    }
    /* (a line that is not a plain 4 or 8 byte access may still use such an address: other sizes) */
    for (i = 0; depot && !escape && i < nl; i++) {
        const char *l = L[i].p, *le = L[i].e;
        if (L[i].kind)
            continue;
        for (p = l; p < le && (p = memchr(p, '%', (size_t)(le - p))) != 0; p++)
            if (p[1] == 'r' && p[2] == 'd' && isdig(p[3])) {
                long n = strtol(p + 3, (char **)&q, 10);
                if (n < nreg && regslot[n])
                    escape = 1;
            }
    }
    if (!depot || escape)
        for (i = 0; i < nl; i++)
            L[i].slot = -1;
    else {
        /* places that overlap stay */
        for (i = 0; i < ns; i++)
            for (k = 0; k < ns; k++)
                if (k != i && S[k].off > S[i].off && S[k].off < S[i].off + S[i].maxw) {
                    S[i].w = S[i].w > 0 ? -2 : S[i].w;
                    S[k].w = S[k].w > 0 ? -2 : S[k].w;
                }
        for (i = 0; i < nl; i++)
            if (L[i].slot >= 0 && S[L[i].slot].w <= 0)
                L[i].slot = -1;
    }
    /* a store and the load of it (with only line numbers, .loc, between them: code made with -g is the same) */
    for (i = 0; i + 1 < nl; i++) {
        long j = i + 1;
        while (j < nl && starts(L[j].p, "\t.loc "))
            j++;
        if (j < nl && L[i].kind == 2 && L[j].kind == 1 && L[i].slot < 0 && L[j].slot < 0 && L[i].w == L[j].w &&
            L[i].ae - L[i].a == L[j].ae - L[j].a && !memcmp(L[i].a, L[j].a, (size_t)(L[i].ae - L[i].a)) &&
            reg_bytes(L[i].x, L[i].xe) == L[i].w && reg_bytes(L[j].x, L[j].xe) == L[i].w)
            L[j].fwd = 1;
    }
    for (i = 0; i < nl && !changed; i++)
        changed = L[i].slot >= 0 || L[i].fwd;
    if (changed) {
        for (k = 0; k < ns; k++)
            if (!escape && depot && S[k].w > 0) {
                sprintf(buf, "\t.reg .b%d %%mL%ld;\n", 8 * S[k].w, k);
                puts_(o, buf);
                locals_slots++;
            }
        for (i = 0; i < nl; i++) {
            LLine *l = &L[i];
            if (l->slot >= 0) {
                sprintf(buf, "\tmov.b%d ", 8 * l->w);
                puts_(o, buf);
                if (l->kind == 1) {
                    put(o, l->x, (size_t)(l->xe - l->x));
                    sprintf(buf, ", %%mL%ld;\n", l->slot);
                    puts_(o, buf);
                } else {
                    char c[64];
                    sprintf(buf, "%%mL%ld, ", l->slot);
                    puts_(o, buf);
                    if (reg_bytes(l->x, l->xe) == l->w)
                        put(o, l->x, (size_t)(l->xe - l->x));
                    else {
                        lconst(l->x, l->xe, l->w, c);
                        puts_(o, c);
                    }
                    puts_(o, ";\n");
                }
            } else if (l->fwd) {
                locals_fwds++;
                sprintf(buf, "\tmov.b%d ", 8 * l->w);
                puts_(o, buf);
                put(o, l->x, (size_t)(l->xe - l->x));
                puts_(o, ", ");
                put(o, l[-1].x, (size_t)(l[-1].xe - l[-1].x));
                puts_(o, ";\n");
            } else {
                put(o, l->p, (size_t)(l->e - l->p));
                puts_(o, "\n");
            }
        }
    }
    free(L);
    free(S);
    free(regslot);
    return changed;
}

/* the '}' that closes the first { .. } at or after p (a function's body: an asm statement's own "{ .. }" lines, a "}"
   at the start of a line too, are inside it), or 0 */
static const char *body_end(const char *p)
{
    int d = 0;
    for (; *p; p++) {
        if (p[0] == '/' && p[1] == '/') {
            while (p[1] && p[1] != '\n')
                p++;
        } else if (*p == '"') {
            while (p[1] && p[1] != '"' && p[1] != '\n')
                p++;
            if (p[1] == '"')
                p++;
        } else if (*p == '{')
            d++;
        else if (*p == '}' && d > 0 && --d == 0)
            return p;
    }
    return 0;
}

static char *locals(const char *text)
{
    Str o;
    const char *p = text, *b, *e, *copied = text;
    int did = 0;
    if (!locals_on())
        return 0;
    memset(&o, 0, sizeof o);
    while ((b = strstr(p, "\n{\n")) != 0 && (e = body_end(b + 1)) != 0) {
        b += 3;
        put(&o, copied, (size_t)(b - copied));
        if (locals_fn(&o, b, e)) {
            did = 1;
            copied = e;
        } else
            copied = b;
        p = e;
    }
    if (!did) {
        free(o.p);
        return 0;
    }
    puts_(&o, copied);
    return o.p;
}

static int verbose(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("MCUDA_VERBOSE");
        v = e && e[0] && e[0] != '0';
    }
    return v;
}

/* The header of a module's text: its lines up to .address_size. */
static void header(Str *s, const char *t)
{
    const char *q = strstr(t, ".address_size");
    if (q && (q = strchr(q, '\n')) != 0)
        put(s, t, (size_t)(q + 1 - t));
    else
        puts_(s, ".version 8.5\n.target sm_86\n.address_size 64\n");
}

static double now(void);

/* ---- loading a kernel ----
   A kernel is loaded when it is first launched (or asked about), by itself: the text the driver gets is the
   kernel, the functions it reaches in its unit and in other units, the shared variables they name and the
   pieces of the device library they call, one text per unit so that each unit's own names stay its own. A
   unit may hold thousands of kernels and megabytes of text for each, of which a program runs a few.
   A device global is one block of device memory for all kernels, made when the first of them is loaded and
   filled from the host object then. Kernels reach it through a table of addresses that each kernel's module
   has for itself (__mcuda_gt, filled when the module is loaded): where the compiler wrote
        mov.u64 %r, NAME;       the text gets       ld.global.u64 %r, [__mcuda_gt+8 k]; */

enum { IT_FUNC, IT_ENTRY, IT_DATA, IT_EXT, IT_PROTO };

static unsigned name_hash(const char *p, int len)
{
    unsigned h = 2166136261U;
    while (len-- > 0)
        h = (h ^ (unsigned char)*p++) * 16777619U;
    return h;
}

/* what the name means in module M: item + 1, -(its device global + 1), 0: nothing */
static int lookup(const Mod *M, const char *p, int len)
{
    unsigned h;
    if (!M->nhtab)
        return 0;
    for (h = name_hash(p, len) & (M->nhtab - 1); M->htab[h]; h = (h + 1) & (M->nhtab - 1)) {
        int v = M->htab[h];
        if (v > 0 ? M->items[v - 1].len == len && memcmp(M->items[v - 1].name, p, (size_t)len) == 0
                  : (int)strlen(M->globname[-v - 1]) == len && memcmp(M->globname[-v - 1], p, (size_t)len) == 0)
            return v;
    }
    return 0;
}

static void hash_put(Mod *M, const char *p, int len, int v)
{
    unsigned h;
    if (lookup(M, p, len))
        return;
    for (h = name_hash(p, len) & (M->nhtab - 1); M->htab[h]; h = (h + 1) & (M->nhtab - 1))
        ;
    M->htab[h] = v;
}

static void item_add(Mod *M, int *cap, int kind, const char *name, int len, const char *b, const char *e)
{
    Item *it;
    if (M->nitems == *cap) {
        *cap = *cap ? 2 * *cap : 64;
        M->items = (Item *)xrealloc(M->items, (size_t)*cap * sizeof *M->items);
    }
    it = &M->items[M->nitems++];
    it->name = name;
    it->len = len;
    it->kind = kind;
    it->b = b;
    it->e = e;
    it->pb = it->pe = 0;
}

/* The parts of module i's text: what it defines and declares, by name. */
static void index_mod(int i)
{
    Mod *M = &mods[i];
    const char *t, *p, *e, *q;
    int cap = 0, k, len;
    if (M->indexed)
        return;
    M->indexed = 1;
    if (M->packed) { /* (the bodies of a packed record, once: after the declarations that take() unpacked) */
        if (mcuda_unpack_body(M->packed, (char *)M->m->ptx)) {
            const char *pf = mcuda_pack_file(M->packed);
            if (pf)
                fprintf(stderr, "mcudahw: %s: its PTX file %s (mcc --cuda-ptx-file) is missing, unreadable or not the one it was "
                                "built with (MCUDA_PTXDIR: where it is now): its functions are missing\n",
                        M->m->name ? M->m->name : "module", pf);
            else
                fprintf(stderr, "mcudahw: %s: damaged packed PTX: its functions are missing\n", M->m->name ? M->m->name : "module");
        }
        M->packed = 0;
    }
    t = M->m->ptx ? M->m->ptx : "";
    for (p = t; *p; p = e) {
        const char *l = p;
        int ext = 0;
        e = strchr(p, '\n');
        e = e ? e + 1 : p + strlen(p);
        if (*l != '.') {
            if (p < M->body)
                put(&M->common, p, (size_t)(e - p));
            continue;
        }
        for (;;) {
            if (starts(l, ".extern ")) {
                ext = 1;
                l += 8;
            } else if (starts(l, ".visible "))
                l += 9;
            else if (starts(l, ".weak "))
                l += 6;
            else
                break;
        }
        if (starts(l, ".func") || starts(l, ".entry")) {
            int entry = l[1] == 'e';
            q = func_name(l + (entry ? 6 : 5), &len);
            if (p < M->body)
                item_add(M, &cap, ext ? IT_EXT : IT_PROTO, q, len, p, e);
            else {
                const char *x = body_end(p);
                e = x ? x + 1 + (x[1] == '\n') : p + strlen(p);
                item_add(M, &cap, entry ? IT_ENTRY : IT_FUNC, q, len, p, e);
            }
        } else if (starts(l, ".global") || starts(l, ".shared") || starts(l, ".const")) {
            if (ext && (l[1] == 'g' || l[1] == 'c'))
                continue; /* a device global: through the table (__constant__: the kernel's own copy) */
            for (q = l; q < e && *q != '[' && *q != ';' && *q != '=' && *q != '\n'; q++)
                ;
            while (q > l && q[-1] == ' ')
                q--;
            for (l = q; l > p && isid((unsigned char)l[-1]); l--)
                ;
            item_add(M, &cap, IT_DATA, l, (int)(q - l), p, e);
        } else if (p < M->body)
            put(&M->common, p, (size_t)(e - p));
    }
    for (M->nhtab = 64; M->nhtab < 2U * (unsigned)(M->nitems + M->nglob) + 2; M->nhtab *= 2)
        ;
    M->htab = (int *)xrealloc(0, M->nhtab * sizeof *M->htab);
    memset(M->htab, 0, M->nhtab * sizeof *M->htab);
    for (k = 0; k < M->nitems; k++)
        if (M->items[k].kind != IT_PROTO)
            hash_put(M, M->items[k].name, M->items[k].len, k + 1);
    for (k = 0; k < M->nglob; k++)
        hash_put(M, M->globname[k], (int)strlen(M->globname[k]), -(k + 1));
    for (k = 0; k < M->nitems; k++)
        if (M->items[k].kind == IT_PROTO) {
            int v = lookup(M, M->items[k].name, M->items[k].len);
            if (v > 0 && M->items[v - 1].kind == IT_FUNC) {
                M->items[v - 1].pb = M->items[k].b;
                M->items[v - 1].pe = M->items[k].e;
            }
        }
    M->kern = (Kern *)xrealloc(0, (size_t)(M->nitems + 1) * sizeof *M->kern);
    memset(M->kern, 0, (size_t)(M->nitems + 1) * sizeof *M->kern);
}

/* what one kernel takes of a module */
typedef struct {
    int mod;
    unsigned char *sel; /* by item */
    Str body;           /* its functions, as they were met */
    char **vis;         /* those that another module calls */
    int nvis;
} Part;

typedef struct {
    Part *part;
    int npart;
    int *stack; /* (part, item) to be read */
    int nstack, capstack;
    int *kg; /* the device globals, in the order of the table */
    int nkg;
    int *kc; /* the __constant__ objects (the kernel's module defines a copy of each) */
    int nkc;
    char **need; /* of the library */
    int nneed, capneed;
    int bad;
} Build;

static int part_of(Build *B, int mod)
{
    int i;
    for (i = 0; i < B->npart; i++)
        if (B->part[i].mod == mod)
            return i;
    index_mod(mod);
    B->part = (Part *)xrealloc(B->part, (size_t)(B->npart + 1) * sizeof *B->part);
    memset(&B->part[B->npart], 0, sizeof *B->part);
    B->part[B->npart].mod = mod;
    B->part[B->npart].sel = (unsigned char *)xrealloc(0, (size_t)mods[mod].nitems + 1);
    memset(B->part[B->npart].sel, 0, (size_t)mods[mod].nitems + 1);
    return B->npart++;
}

static void want(Build *B, int pi, int item)
{
    int kind = mods[B->part[pi].mod].items[item].kind;
    if (B->part[pi].sel[item])
        return;
    B->part[pi].sel[item] = 1;
    if (kind != IT_FUNC && kind != IT_ENTRY)
        return;
    if (B->nstack + 2 > B->capstack) {
        B->capstack = B->capstack ? 2 * B->capstack : 64;
        B->stack = (int *)xrealloc(B->stack, (size_t)B->capstack * sizeof *B->stack);
    }
    B->stack[B->nstack++] = pi;
    B->stack[B->nstack++] = item;
}

/* a function that module mod declares outside itself: another module's, or the library's */
static void want_ext(Build *B, int mod, const Item *x)
{
    Mod *M = &mods[mod];
    int k, j, len = x->len - 8;
    if (len <= 0 || memcmp(x->name, "__mcuda_", 8))
        return;
    for (k = 0; k < M->next; k++)
        if ((int)strlen(M->ext[k]) == len && memcmp(M->ext[k], x->name + 8, (size_t)len) == 0)
            break;
    if (k == M->next)
        return;
    if (M->extdef[k] >= 0) {
        int pi = part_of(B, M->extdef[k]), v = lookup(&mods[M->extdef[k]], M->ext[k], len);
        Part *P = &B->part[pi];
        if (v > 0 && mods[M->extdef[k]].items[v - 1].kind == IT_FUNC) {
            want(B, pi, v - 1);
            P = &B->part[pi];
            for (j = 0; j < P->nvis && strcmp(P->vis[j], M->ext[k]); j++)
                ;
            if (j == P->nvis) {
                P->vis = (char **)xrealloc(P->vis, (size_t)(P->nvis + 1) * sizeof *P->vis);
                P->vis[P->nvis++] = M->ext[k];
            }
        }
        return;
    }
    if (len == 6 && memcmp(x->name + 8, "printf", 6) == 0)
        return; /* the driver's vprintf: printf_calls */
    for (j = 0; j < B->nneed && ((int)strlen(B->need[j]) != x->len || memcmp(B->need[j], x->name, (size_t)x->len)); j++)
        ;
    if (j == B->nneed) {
        if (B->nneed == B->capneed) {
            B->capneed = B->capneed ? 2 * B->capneed : 32;
            B->need = (char **)xrealloc(B->need, (size_t)B->capneed * sizeof *B->need);
        }
        B->need[B->nneed++] = xstrndup(x->name, (size_t)x->len);
    }
}

/* One function of a part: its text goes to the part's, and what it names is wanted. */
static void take_fn(Build *B, int pi, int item)
{
    int mod = B->part[pi].mod;
    Mod *M = &mods[mod];
    const Item *it = &M->items[item];
    const char *e = it->e, *copied = it->b, *l, *le, *q, *t;
    for (l = it->b; l < e; l = le) {
        const char *g = 0;
        int gk = -1, glen = 0;
        le = (const char *)memchr(l, '\n', (size_t)(e - l));
        le = le ? le + 1 : e;
        for (q = l; q < le;) {
            int c = (unsigned char)*q;
            if (!isid(c)) {
                q++;
                continue;
            }
            for (t = q + 1; t < le && isid((unsigned char)*t); t++)
                ;
            if (!(c >= '0' && c <= '9') && (q == l || (q[-1] != '%' && q[-1] != '.')) && t - q > 1) {
                int v = lookup(M, q, (int)(t - q));
                if (v > 0) {
                    want(B, pi, v - 1);
                    if (M->items[v - 1].kind == IT_EXT)
                        want_ext(B, mod, &M->items[v - 1]);
                } else if (v < 0) {
                    g = q;
                    gk = -v - 1;
                    glen = (int)(t - q);
                }
            }
            q = t;
        }
        if (g && globs[M->glob[gk]].cnst) {
            /* mov.u64 %r, NAME; -> the copy's name in the kernel's module (the address in the .const space, or made generic
               by the cvta.const that follows) */
            int k;
            if (!(g[glen] == ';' && g > l + 6 && g[-1] == ' ' && g[-2] == ',' && (starts(l, "\tmov.u64 %") || starts(l, "\tmov.b64 %")))) {
                fprintf(stderr, "mcuda: %s: a use of __constant__ %s that the run time does not know: %.*s", M->m->name ? M->m->name : "?",
                        M->globname[gk], (int)(le - l), l);
                B->bad = 1;
            } else {
                for (k = 0; k < B->nkc && B->kc[k] != M->glob[gk]; k++)
                    ;
                if (k == B->nkc) {
                    B->kc = (int *)xrealloc(B->kc, (size_t)(B->nkc + 1) * sizeof *B->kc);
                    B->kc[B->nkc++] = M->glob[gk];
                }
                put(&B->part[pi].body, copied, (size_t)(g - copied));
                puts_(&B->part[pi].body, globs[M->glob[gk]].devname);
                copied = g + glen;
            }
        } else if (g) {
            if (starts(l, "\tmov.u64 %") && g[glen] == ';' && g > l + 11 && g[-1] == ' ' && g[-2] == ',') {
                char at[64];
                int k;
                for (k = 0; k < B->nkg && B->kg[k] != M->glob[gk]; k++)
                    ;
                if (k == B->nkg) {
                    B->kg = (int *)xrealloc(B->kg, (size_t)(B->nkg + 1) * sizeof *B->kg);
                    B->kg[B->nkg++] = M->glob[gk];
                }
                put(&B->part[pi].body, copied, (size_t)(l - copied));
                puts_(&B->part[pi].body, "\tld.global.u64 ");
                put(&B->part[pi].body, l + 9, (size_t)(g - 2 - (l + 9)));
                sprintf(at, ", [__mcuda_gt+%d];\n", 8 * k);
                puts_(&B->part[pi].body, at);
                copied = le;
            } else {
                fprintf(stderr, "mcuda: %s: a use of device global %s that the run time does not know: %.*s", M->m->name ? M->m->name : "?",
                        M->globname[gk], (int)(le - l), l);
                B->bad = 1;
            }
        }
    }
    put(&B->part[pi].body, copied, (size_t)(e - copied));
}

/* the block of device memory of device global j on the thread's device */
static int glob_dev(int j)
{
    int r, d = hw_cur();
    if (globs[j].dev[d])
        return 0;
    r = hw.MemAlloc(&globs[j].dev[d], globs[j].size ? globs[j].size : 1);
    if (!r)
        r = hw.MemcpyHtoD(globs[j].dev[d], globs[j].host, globs[j].size);
    if (r) {
        fprintf(stderr, "mcuda: device global %s: error %d\n", globs[j].name, r);
        globs[j].dev[d] = 0;
    }
    return r;
}

/* ---- MCUDA_PROF=cta: each block's start and end, by %globaltimer ----
   The kernel's .entry gets a global __mcuda_pt_<kernel> (the address of a table the run time fills in, 0: not
   recorded); its thread (0,0,0) writes the block's start to entry [block] of the table, and every warp leaving it
   (each ret / exit becomes a branch to one end) raises the block's end with atom.max. The launch (prof_launch) zeroes
   the table, waits for the kernel and reads it: the sum of the blocks' times over the kernel's span is the blocks
   resident on average, the achieved occupancy with no counters. Blocks past PT_MAX are not recorded. */
#define PT_MAX (1u << 20)
static const char *pt_kname; /* the kernel the pass is for (job_prep) */

static int pt_on(void)   /* 1: MCUDA_PROF=cta; 2: MCUDA_PROF=phase (see phase_time) */
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("MCUDA_PROF");
        on = v && !strcmp(v, "cta") ? 1 : v && !strcmp(v, "phase") ? 2 : 0;
    }
    return on;
}
static char *phase_time(const char *t);

/* the block's entry of the table in %__pt1, or a branch to skip when there is none */
static void pt_addr(Str *o, const char *skip)
{
    char b[600];
    sprintf(b, "\tld.global.u64 %%__pt1, [__mcuda_pt_%.300s];\n\tsetp.eq.u64 %%__pp0, %%__pt1, 0;\n\t@%%__pp0 bra %s;\n"
               "\tmov.u32 %%__pu1, %%ctaid.x;\n\tmov.u32 %%__pu2, %%ctaid.y;\n\tmov.u32 %%__pu3, %%ctaid.z;\n"
               "\tmov.u32 %%__pu4, %%nctaid.x;\n\tmov.u32 %%__pu5, %%nctaid.y;\n\tmad.lo.u32 %%__pu3, %%__pu3, %%__pu5, %%__pu2;\n"
               "\tmad.lo.u32 %%__pu3, %%__pu3, %%__pu4, %%__pu1;\n\tsetp.ge.u32 %%__pp0, %%__pu3, %u;\n\t@%%__pp0 bra %s;\n"
               "\tmul.wide.u32 %%__pt2, %%__pu3, 16;\n\tadd.s64 %%__pt1, %%__pt1, %%__pt2;\n",
            pt_kname, skip, PT_MAX, skip);
    puts_(o, b);
}

static char *cta_time(const char *t)
{
    const char *p, *ent = 0, *ls, *ob, *ce, *q;
    size_t kn = pt_kname ? strlen(pt_kname) : 0;
    Str o = {0, 0, 0};
    char b[400];
    if (!pt_kname || !pt_on())
        return 0;
    if (pt_on() == 2)
        return phase_time(t);
    for (p = strstr(t, ".entry"); p && !ent; p = strstr(p + 6, ".entry")) {
        q = p + 6;
        while (*q == ' ' || *q == '\t' || *q == '\n')
            q++;
        if (!strncmp(q, pt_kname, kn) && !isid(q[kn]))
            ent = p;
    }
    if (!ent || !(ob = strchr(ent, '{')) || !(ce = body_end(ob)))
        return 0;
    for (ls = ent; ls > t && ls[-1] != '\n'; ls--)
        ;
    put(&o, t, (size_t)(ls - t));
    sprintf(b, ".global .align 8 .u64 __mcuda_pt_%.300s;\n", pt_kname);
    puts_(&o, b);
    put(&o, ls, (size_t)(ob + 1 - ls));
    puts_(&o, "\n\t.reg .b64 %__pt<4>;\n\t.reg .b32 %__pu<6>;\n\t.reg .pred %__pp<2>;\n"
              "\tmov.u32 %__pu0, %tid.x;\n\tmov.u32 %__pu1, %tid.y;\n\tor.b32 %__pu0, %__pu0, %__pu1;\n"
              "\tmov.u32 %__pu1, %tid.z;\n\tor.b32 %__pu0, %__pu0, %__pu1;\n\tsetp.ne.u32 %__pp1, %__pu0, 0;\n"
              "\t@%__pp1 bra $__mcuda_pt_go;\n");
    pt_addr(&o, "$__mcuda_pt_go");
    puts_(&o, "\tmov.u64 %__pt0, %globaltimer;\n\tst.global.u64 [%__pt1], %__pt0;\n$__mcuda_pt_go:\n");
    /* the body, each ret / exit a branch to the end */
    for (p = ob + 1; p < ce;) {
        if (p[0] == '/' && p[1] == '/') {
            q = p;
            while (q < ce && *q != '\n')
                q++;
            put(&o, p, (size_t)(q - p));
            p = q;
            continue;
        }
        if (!isid(p[-1]) && p[-1] != '.' && p[-1] != '%' && p[-1] != '$') {
            size_t w = !strncmp(p, "ret", 3) && !isid(p[3]) ? 3 : !strncmp(p, "exit", 4) && !isid(p[4]) ? 4 : 0;
            if (w) {
                q = p + w;
                if (!strncmp(q, ".uni", 4))
                    q += 4;
                while (*q == ' ' || *q == '\t')
                    q++;
                if (*q == ';') {
                    puts_(&o, "bra $__mcuda_pt_end;");
                    p = q + 1;
                    continue;
                }
            }
        }
        put(&o, p, 1);
        p++;
    }
    puts_(&o, "$__mcuda_pt_end:\n\tmov.u32 %__pu0, %laneid;\n\tsetp.ne.u32 %__pp1, %__pu0, 0;\n\t@%__pp1 bra $__mcuda_pt_ret;\n");
    pt_addr(&o, "$__mcuda_pt_ret");
    puts_(&o, "\tmov.u64 %__pt0, %globaltimer;\n\tatom.global.max.u64 %__pt3, [%__pt1+8], %__pt0;\n$__mcuda_pt_ret:\n\tret;\n");
    puts_(&o, ce);
    return o.p;
}

/* ---- MCUDA_PROF=phase: where a kernel's warps spend their cycles, by %clock64 ----
   An own-stack timing profiler with no counters: it works on any GPU and either SASS (own, ptxas), as the same PTX goes
   to both. Each warp reads its SM's cycle counter at the kernel's entry, before the first instruction whose text holds
   MCUDA_PROF_MARK (default "mma.": a conv's or GEMM's main loop), after the last one, and at its end (every ret / exit a
   branch there, as cta_time does). Lane 0 of each warp adds the three spans to the kernel's table with atom.add: the
   cycles before the first mark (prologue: staging, address arithmetic), from the first to the last (the marked work), and
   after it (epilogue: statistics, stores), and the count of warps. A warp that reaches no mark counts all as prologue; one
   that does not pass the point after the last (a branch around it) counts all after its first mark as marked.
   The launch (prof_launch) zeroes the table, waits for the kernel and adds it to the kernel's record; at exit the
   "#mcuda-phase" lines give the mean cycles a warp for each (MCUDA_PROF_OUT, else standard error). The reads cost a few
   cycles each and one 64-bit register for each of four values. The kernels: as MCUDA_PROF=cta, every launched one. */
static char *phase_time(const char *t)
{
    const char *p, *ent = 0, *ls, *ob, *ce, *q, *m0 = 0, *m1 = 0, *mk = getenv("MCUDA_PROF_MARK");
    size_t kn = pt_kname ? strlen(pt_kname) : 0, ml;
    Str o = {0, 0, 0};
    char b[400];
    if (!mk || !*mk)
        mk = "mma.";
    ml = strlen(mk);
    for (p = strstr(t, ".entry"); p && !ent; p = strstr(p + 6, ".entry")) {
        q = p + 6;
        while (*q == ' ' || *q == '\t' || *q == '\n')
            q++;
        if (!strncmp(q, pt_kname, kn) && !isid(q[kn]))
            ent = p;
    }
    if (!ent || !(ob = strchr(ent, '{')) || !(ce = body_end(ob)))
        return 0;
    /* the first and the last marked instruction: the start of its line, the end of its statement */
    for (p = ob + 1; p < ce && (q = strstr(p, mk)) && q < ce; p = q + ml) {
        const char *l = q;
        while (l > ob && l[-1] != '\n')
            l--;
        if (!m0)
            m0 = l;
        m1 = strchr(q, ';');
        if (!m1 || m1 >= ce)
            return 0;
        m1++;
    }
    for (ls = ent; ls > t && ls[-1] != '\n'; ls--)
        ;
    put(&o, t, (size_t)(ls - t));
    sprintf(b, ".global .align 8 .u64 __mcuda_pt_%.300s;\n", pt_kname);
    puts_(&o, b);
    put(&o, ls, (size_t)(ob + 1 - ls));
    puts_(&o, "\n\t.reg .b64 %__qh<8>;\n\t.reg .b32 %__qu<2>;\n\t.reg .pred %__qp<2>;\n"
              "\tmov.u64 %__qh0, %clock64;\n\tmov.u64 %__qh1, 0;\n\tmov.u64 %__qh2, 0;\n");
    for (p = ob + 1; p < ce;) {
        if (p == m0)
            puts_(&o, "\tsetp.eq.u64 %__qp0, %__qh1, 0;\n\t@%__qp0 mov.u64 %__qh1, %clock64;\n");
        if (p[0] == '/' && p[1] == '/') {
            q = p;
            while (q < ce && *q != '\n')
                q++;
            put(&o, p, (size_t)(q - p));
            p = q;
            continue;
        }
        if (!isid(p[-1]) && p[-1] != '.' && p[-1] != '%' && p[-1] != '$') {
            size_t w = !strncmp(p, "ret", 3) && !isid(p[3]) ? 3 : !strncmp(p, "exit", 4) && !isid(p[4]) ? 4 : 0;
            if (w) {
                q = p + w;
                if (!strncmp(q, ".uni", 4))
                    q += 4;
                while (*q == ' ' || *q == '\t')
                    q++;
                if (*q == ';') {
                    puts_(&o, "bra $__mcuda_ph_end;");
                    p = q + 1;
                    continue;
                }
            }
        }
        put(&o, p, 1);
        p++;
        if (p == m1)
            puts_(&o, "\n\tmov.u64 %__qh2, %clock64;\n");
    }
    puts_(&o, "$__mcuda_ph_end:\n\tmov.u64 %__qh3, %clock64;\n\tsetp.eq.u64 %__qp0, %__qh1, 0;\n"
              "\t@%__qp0 mov.u64 %__qh1, %__qh3;\n\tsetp.lt.u64 %__qp0, %__qh2, %__qh1;\n\t@%__qp0 mov.u64 %__qh2, %__qh3;\n"
              "\tmov.u32 %__qu0, %laneid;\n\tsetp.ne.u32 %__qp1, %__qu0, 0;\n\t@%__qp1 bra $__mcuda_ph_ret;\n");
    sprintf(b, "\tld.global.u64 %%__qh4, [__mcuda_pt_%.300s];\n\tsetp.eq.u64 %%__qp0, %%__qh4, 0;\n\t@%%__qp0 bra $__mcuda_ph_ret;\n", pt_kname);
    puts_(&o, b);
    puts_(&o, "\tsub.u64 %__qh5, %__qh1, %__qh0;\n\tred.global.add.u64 [%__qh4], %__qh5;\n"
              "\tsub.u64 %__qh5, %__qh2, %__qh1;\n\tred.global.add.u64 [%__qh4+8], %__qh5;\n"
              "\tsub.u64 %__qh5, %__qh3, %__qh2;\n\tred.global.add.u64 [%__qh4+16], %__qh5;\n"
              "\tmov.u64 %__qh5, 1;\n\tred.global.add.u64 [%__qh4+24], %__qh5;\n$__mcuda_ph_ret:\n\tret;\n");
    puts_(&o, ce);
    return o.p;
}

static char *pass(char *text, char *(*f)(const char *), const char *keep)
{
    char *in = f(text);
    if (!in)
        return text;
    if (text != keep)
        free(text);
    return in;
}

/* the texts of one kernel, ready for the driver */
typedef struct {
    Str *texts, lib, data;
    const char **tname;
    int ntext;
    int *kg, nkg; /* its device globals, in the order of its table */
    int *kc, nkc; /* its __constant__ objects */
    char path[1100], kname[300];
    int have_path, r;
    size_t bytes;
    u64 h1, h2; /* (what the cache's name starts from: the program's part of it) */
    void *own;   /* job_compile: the code we made ourselves (job_own), until the job is done with */
    int merged;  /* job_merge: texts[0] is all of them, and these are what it was: */
    Str text0;
    int ntext0;
} Job;

/* Whether the kernel's code is made here (sass/: px_cubin by way of sass.c) and not by the driver's PTX compiler:
   MCUDA_SASS=own / MCUDA_SASS=driver says so for every kernel of the program; without it, a kernel of a unit that
   mcc compiled with --cuda-sass=own, which writes the line below into the head of its PTX. A kernel our code
   refuses stops the program with the instruction named: nothing is left to the other compiler unasked. */
/* (what a unit compiled with --cuda-sass=own names, so that it does not link with a run time that would not
   read its line: src/ptx.c) */
void __mcuda_sass_own(void) {}

/* A kernel MCUDA_SASS=own leaves to the driver's compiler: said on stderr, and a line "kernel sm_XY reason" appended to
   MCUDA_SASS_FALLBACKS when set (every process of a program: each line written whole), so the gaps can be counted. */
static void sass_fallback(const char *kname, const char *why)
{
    const char *f = getenv("MCUDA_SASS_FALLBACKS");
    int major = 0, minor = 0;
    hw.DeviceGetAttribute(&major, 75, hw_dev);
    hw.DeviceGetAttribute(&minor, 76, hw_dev);
    fprintf(stderr, "mcuda: own SASS fallback: %s (sm_%d%d): %s: the driver's compiler instead\n", kname, major, minor, why);
    fflush(stderr);
    if (f && *f) {
        char line[1024];
        int n = snprintf(line, sizeof line - 1, "%.400s sm_%d%d %.500s\n", kname, major, minor, why);
        int fd = open(f, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd >= 0) {
            if (n > (int)sizeof line - 1)
                n = (int)sizeof line - 1;
            if (write(fd, line, (size_t)n) < 0) {
            }
            close(fd);
        }
    }
}

/* the device is one our code is for: sm_120's, sm_100 / sm_103's, Ampere / Ada's (sm_80, sm_86, sm_87, sm_89; sass.c's
   sass_set_sm); another GPU's kernels go to the driver's compiler */
extern int hw_amd_on;

/* (an AMD GPU says compute capability 8.6, amd.c's cc_major / cc_minor: its kernels are our AMD compiler's from the
   PTX, never NVIDIA's SASS) */
static int own_arch(void)
{
    int major = 0, minor = 0;
    if (hw_amd_on)
        return 0;
    if (hw.DeviceGetAttribute(&major, 75 /* COMPUTE_CAPABILITY_MAJOR */, hw_dev) ||
        hw.DeviceGetAttribute(&minor, 76 /* COMPUTE_CAPABILITY_MINOR */, hw_dev))
        return 0;
    return major == 12 || major == 10 || (major == 8 && (minor == 0 || minor == 6 || minor == 7 || minor == 9));
}

static int job_own(const Job *J)
{
    static int env = -1;
    int i;
    if (env < 0) {
        const char *e = getenv("MCUDA_SASS");
        env = !e ? 2 : !strcmp(e, "own") ? 1 : 0;
        if (e && strcmp(e, "own") && strcmp(e, "driver") && strcmp(e, "auto") && strcmp(e, "super")) {
            /* (not "taken as driver": who asks for our code and misspells it would time the other compiler's) */
            fprintf(stderr, "mcuda: fatal: MCUDA_SASS=%s: it is own, driver, auto or super\n", e);
            fflush(stderr);
            exit(1);
        }
    }
    {
        if (!own_arch()) {
            static int said;
            if (env == 1 && !hw_amd_on && !said++) /* (asked for: once a process, the whole GPU is the gap; an AMD GPU has no SASS at all) */
                sass_fallback("*", "no own SASS assembler for this GPU");
            return 0;
        }
    }
    if (env == 1 && getenv("MCUDA_SASS_BISECT")) {
        /* MCUDA_SASS_BISECT=MASK:VALUE (hexadecimal): our code only for the kernels whose texts' hash has VALUE in the
           bits of MASK, the driver's for the others - halving the set until one kernel is left finds the one our code
           makes wrong; MCUDA_VERBOSE names who is made how */
        unsigned long long mask = 0, val = 0, h = 1469598103934665603ULL;
        const char *b = getenv("MCUDA_SASS_BISECT");
        mask = strtoull(b, 0, 16);
        if (strchr(b, ':'))
            val = strtoull(strchr(b, ':') + 1, 0, 16);
        for (i = 0; i < J->ntext; i++)
            if (J->texts[i].p)
                h = fnv(h, J->texts[i].p, J->texts[i].len);
        h = fnv(h, J->kname, strlen(J->kname));
        if ((h & mask) != val)
            return 0;
        if (getenv("MCUDA_VERBOSE"))
            fprintf(stderr, "mcuda: bisect: %s (hash %016llx) ours\n", J->kname, h);
        if (getenv("MCUDA_SASS_BISECT_DUMP")) { /* (the texts of each kernel ours: DIR/HASH.N.ptx) */
            char fn[1200];
            FILE *df;
            for (i = 0; i < J->ntext; i++)
                if (J->texts[i].p) {
                    snprintf(fn, sizeof fn, "%s/%016llx.%d.ptx", getenv("MCUDA_SASS_BISECT_DUMP"), h, i);
                    if ((df = fopen(fn, "w")) != 0) {
                        fwrite(J->texts[i].p, 1, J->texts[i].len, df);
                        fclose(df);
                    }
                }
        }
    }
    if (env != 2)
        return env;
    for (i = 0; i < J->ntext; i++)
        if (J->texts[i].p && strstr(J->texts[i].p, "\n// sass: own\n"))
            return 1;
    return 0;
}

/* the compiler's knobs in the environment: every PX_* and SASS_* variable, NAME=VALUE, in the order of their names.
   Each changes the code made for the same text (PX_SCHEDV the order, PX_NOMMARZ ...), and the cache's key had only
   PX_FAST: a run with a knob against a shared cache stored its code under the plain key, and later runs loaded it. */
extern char **environ;
static int knob_cmp(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }
static void knob_hash(u64 *h1, u64 *h2)
{
    const char *k[256];
    int n = 0, i;
    for (i = 0; environ && environ[i]; i++)
        if ((!strncmp(environ[i], "PX_", 3) || !strncmp(environ[i], "SASS_", 5)) && n < 256)
            k[n++] = environ[i];
    if (!n)
        return; /* (no knob: the key as before) */
    qsort(k, (size_t)n, sizeof k[0], knob_cmp);
    for (i = 0; i < n; i++) {
        *h1 = fnv(*h1, k[i], strlen(k[i]) + 1);
        *h2 = fnv(*h2 * 31 + 11, k[i], strlen(k[i]) + 1);
    }
}

/* the cache's file for the job's texts as they are now, on this device under this driver */
extern const char hw_amd_stamp[];
static void job_path(Job *J)
{
    u64 h1 = J->h1, h2 = J->h2;
    char dn[256];
    int i, ver = 0;
    J->bytes = 0;
    for (i = 0; i < J->ntext; i++) {
        h1 = fnv(h1, J->texts[i].p, J->texts[i].len + 1);
        h2 = fnv(h2 * 31 + 7, J->texts[i].p, J->texts[i].len + 1);
        J->bytes += J->texts[i].len;
    }
    dn[0] = 0;
    hw.DeviceGetName(dn, 255, hw_dev);
    hw.DriverGetVersion(&ver);
    if (job_own(J)) { /* (our code, and of this build of it) */
        /* Our code depends on the compute capability and, of the driver, only on whether it is older than CUDA 13 (the
           ELF header, hw_sass_cubin) - not on the GPU's name or the driver's exact version: keyed by those alone, so a
           cache made on one sm_120 card (or a dry run on it) serves every sm_120 card under any driver. Keyed by the name
           and the version, an RTX 5090 pod found nothing of an RTX 5060 Ti's warm cache and compiled every kernel again
           on the GPU's clock. (A kernel our code refuses is made by the driver's compiler and kept under this key too:
           a driver that cannot load another's code gets an error from ModuleLoadData, and the file is made again.) */
        int maj = 0, min = 0;
        char ak[64];
        /* (PX_FAST, and under it PX_FAST_NOPICK: other code for the same PTX, px_cc.c px_compile1) */
        const char *mo = !(getenv("PX_FAST") && atoi(getenv("PX_FAST")) > 0) ? "sass own" : getenv("PX_FAST_NOPICK") ? "sass own fast nopick" : "sass own fast";
        hw.DeviceGetAttribute(&maj, 75, hw_dev);
        hw.DeviceGetAttribute(&min, 76, hw_dev);
        sprintf(ak, "sm_%d%d%s", maj, min, ver > 0 && ver < 13000 ? " abi7" : "");
        h1 = fnv(h1, ak, strlen(ak));
        h2 = fnv(h2, ak, strlen(ak));
        h1 = fnv(h1, mo, strlen(mo));
        h2 = fnv(h2, hw_sass_stamp, strlen(hw_sass_stamp));
    } else {
        h1 = fnv(h1, dn, strlen(dn));
        h2 = fnv(h2, (const char *)&ver, sizeof ver);
    }
    if (hw_amd_on) /* (an AMD GPU: our compiler's code, of this build) */
        h2 = fnv(h2, hw_amd_stamp, strlen(hw_amd_stamp));
    knob_hash(&h1, &h2); /* (whoever's code: what the knobs make is not the plain key's) */
    J->have_path = cache_path(J->path, sizeof J->path, h1, h2);
}

static void job_merge(Job *J);
static int idc(int c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$'; }

static void job_free(Job *J)
{
    int i;
    if (J->merged)
        free(J->text0.p);
    for (i = 0; i < J->ntext; i++)
        if (J->texts[i].cap)
            free(J->texts[i].p);
    free(J->lib.p);
    free(J->data.p);
    free(J->own);
    free(J->texts);
    free((void *)J->tname);
    free(J->kg);
    free(J->kc);
}

/* Kernel `item` of module mod as a job; J->r if its text cannot be made. Lock held. */
static void job_prep(Job *J, int mod, int item)
{
    Build B;
    int i, k, j, r = 0;
    u64 h1 = 1469598103934665603ULL, h2 = 88172645463325252ULL;
    memset(J, 0, sizeof *J);
    memset(&B, 0, sizeof B);
    memset(&B, 0, sizeof B);
    sprintf(J->kname, "%.290s", mods[mod].items[item].name);
    J->kname[mods[mod].items[item].len < 290 ? mods[mod].items[item].len : 290] = 0;
    want(&B, part_of(&B, mod), item);
    while (B.nstack) {
        B.nstack -= 2;
        take_fn(&B, B.stack[B.nstack], B.stack[B.nstack + 1]);
    }
    if (B.bad)
        r = 218;
    J->texts = (Str *)xrealloc(0, (size_t)(B.npart + 2) * sizeof *J->texts);
    J->tname = (const char **)xrealloc(0, (size_t)(B.npart + 2) * sizeof *J->tname);
    memset(J->texts, 0, (size_t)(B.npart + 2) * sizeof *J->texts);
    for (i = 0; !r && i < B.npart; i++) {
        Part *P = &B.part[i];
        Mod *M = &mods[P->mod];
        Str s;
        char **from, **to, *t;
        int n = 0;
        memset(&s, 0, sizeof s);
        put(&s, M->common.p ? M->common.p : "", M->common.len);
        if (B.nkg) {
            char line[80];
            sprintf(line, ".extern .global .align 8 .u64 __mcuda_gt[%d];\n", B.nkg);
            puts_(&s, line);
        }
        for (k = 0; k < B.nkc; k++) {
            char line[400];
            const Glob *G = &globs[B.kc[k]];
            sprintf(line, ".extern .const .align %u .b8 %.300s[%lu];\n", G->align, G->devname, (unsigned long)G->size);
            puts_(&s, line);
        }
        for (k = 0; k < M->nitems; k++)
            if (P->sel[k]) {
                const Item *it = &M->items[k];
                if (it->kind == IT_EXT || it->kind == IT_DATA)
                    put(&s, it->b, (size_t)(it->e - it->b));
                else if (it->pb)
                    put(&s, it->pb, (size_t)(it->pe - it->pb));
            }
        put(&s, P->body.p ? P->body.p : "", P->body.len);
        from = (char **)xrealloc(0, (size_t)(M->next + 1) * sizeof *from);
        to = (char **)xrealloc(0, (size_t)(M->next + 1) * sizeof *to);
        for (k = 0; k < M->next; k++)
            if (M->extdef[k] >= 0) {
                from[n] = (char *)xrealloc(0, strlen(M->ext[k]) + 9);
                sprintf(from[n], "__mcuda_%s", M->ext[k]);
                to[n++] = M->ext[k];
            }
        t = rewrite(s.p, from, to, n, P->vis, P->nvis);
        if (t) {
            free(s.p);
            s.p = t;
        }
        for (k = 0; k < n; k++)
            free(from[k]);
        free(from);
        free(to);
        s.p = pass(s.p, inline_calls, 0);
        s.p = pass(s.p, locals, 0);
        s.p = pass(s.p, printf_calls, 0);
        pt_kname = J->kname;
        s.p = pass(s.p, cta_time, 0); /* (MCUDA_PROF=cta) */
        J->texts[J->ntext].p = s.p;
        J->texts[J->ntext].len = strlen(s.p);
        J->texts[J->ntext].cap = 1; /* to be freed */
        J->tname[J->ntext++] = M->m->name ? M->m->name : "module";
    }
    /* the pieces of the device library that are called, and what those call */
    header(&J->lib, mods[mod].m->ptx ? mods[mod].m->ptx : "");
    for (j = 0; !r && j < B.nneed; j++) {
        const struct HwLibPiece *pc = lib_find(B.need[j]);
        const char *d, *de;
        if (!pc) {
            fprintf(stderr, "mcuda: %s: device code calls %s, which nothing defines\n", J->kname, B.need[j] + 8);
            r = 218;
            continue;
        }
        for (d = pc->deps; d && *d; d = *de ? de + 1 : de) {
            de = strchr(d, ' ');
            if (!de)
                de = d + strlen(d);
            for (k = 0; k < B.nneed && (strlen(B.need[k]) != (size_t)(de - d) || memcmp(B.need[k], d, (size_t)(de - d))); k++)
                ;
            if (k == B.nneed && de > d) {
                if (B.nneed == B.capneed) {
                    B.capneed = B.capneed ? 2 * B.capneed : 32;
                    B.need = (char **)xrealloc(B.need, (size_t)B.capneed * sizeof *B.need);
                }
                B.need[B.nneed++] = xstrndup(d, (size_t)(de - d));
            }
        }
    }
    if (r)
        goto out;
    /* (its tables first, then declarations of all its functions: a piece may call one that comes later) */
    for (j = 0; j < B.nneed; j++) {
        const struct HwLibPiece *pc = lib_find(B.need[j]);
        if (pc->text[0] == '.' && pc->text[1] == 'g') {
            puts_(&J->lib, ".visible ");
            puts_(&J->lib, pc->text);
        }
    }
    for (j = 0; j < B.nneed; j++) {
        const struct HwLibPiece *pc = lib_find(B.need[j]);
        const char *b = strstr(pc->text, "\n{");
        if (pc->text[0] == '.' && pc->text[1] == 'g')
            continue;
        puts_(&J->lib, ".visible ");
        put(&J->lib, pc->text, b ? (size_t)(b - pc->text) : 0);
        puts_(&J->lib, ";\n");
    }
    for (j = 0; j < B.nneed; j++) {
        const struct HwLibPiece *pc = lib_find(B.need[j]);
        if (pc->text[0] == '.' && pc->text[1] == 'g')
            continue;
        puts_(&J->lib, ".visible ");
        puts_(&J->lib, pc->text);
    }
    if (B.nneed) {
        J->lib.p = pass(J->lib.p, locals, 0);
        J->lib.len = strlen(J->lib.p);
        J->texts[J->ntext] = J->lib;
        J->texts[J->ntext].cap = 0;
        J->tname[J->ntext++] = "mcuda device library";
    }
    /* the table of its device globals, and its copies of the __constant__ objects */
    if (B.nkg || B.nkc) {
        char line[400];
        header(&J->data, mods[mod].m->ptx ? mods[mod].m->ptx : "");
        if (B.nkg) {
            sprintf(line, ".visible .global .align 8 .u64 __mcuda_gt[%d];\n", B.nkg);
            puts_(&J->data, line);
        }
        for (k = 0; k < B.nkc; k++) {
            const Glob *G = &globs[B.kc[k]];
            sprintf(line, ".visible .const .align %u .b8 %.300s[%lu];\n", G->align, G->devname, (unsigned long)G->size);
            puts_(&J->data, line);
        }
        J->texts[J->ntext] = J->data;
        J->texts[J->ntext].cap = 0;
        J->tname[J->ntext++] = "mcuda device globals";
    }

    J->h1 = h1;
    J->h2 = h2;
    job_merge(J);
    job_path(J);
out:
    for (j = 0; j < B.nneed; j++)
        free(B.need[j]);
    free(B.need);
    for (i = 0; i < B.npart; i++) {
        free(B.part[i].sel);
        free(B.part[i].body.p);
        free(B.part[i].vis);
    }
    free(B.part);
    free(B.stack);
    J->kg = B.kg;
    J->nkg = B.nkg;
    J->kc = B.kc;
    J->nkc = B.nkc;
    J->r = r;
}

/* One compile at a time in a process: the driver's compiler (libnvidia-ptxjitcompiler, 595.112) does not stand two
   threads in it, one loading a program and one compiling another kernel; ufsm's bench_s2b fell in it (SIGSEGV
   under cuModuleLoadDataEx) every time the thread of MCUDA_SPEC compiled a copy while the program's first launch
   of another kernel compiled that. Held around every cuModuleLoadDataEx of a text and every link; taken after the
   lock of this file where both are held, never before it. (So the threads of MCUDA_PRECOMPILE_THREADS=1 compile
   in turn; the processes of MCUDA_PRECOMPILE=N, the default, are what compiles side by side.) */
static pthread_mutex_t jit_mu = PTHREAD_MUTEX_INITIALIZER;
static void jit_enter(void) { pthread_mutex_lock(&jit_mu); }
static void jit_leave(void) { pthread_mutex_unlock(&jit_mu); }

/* A driver older than the PTX: one message naming the CUDA version needed, then stop (MCUDA_LOAD_SOFT=1: go on, the
   driver's errors follow). A 13.0-driver pod (11-29) gave 2198 JIT errors for mcc's .version 9.1 instead; lowering the
   version does not help, the fp4 block-scaled MMA (scale_vec::4X, ue8m0) needs 9.1. MCUDA_PTXVER=M.m: as a driver that
   reads up to PTX M.m (cuda/tests/ptxcap.sh). */
static void job_check_version(Job *J)
{
    static const struct {
        int cuda;
        const char *ptx;
    } tab[] = {{12000, "8.0"}, {12010, "8.1"}, {12020, "8.2"}, {12030, "8.3"}, {12040, "8.4"}, {12050, "8.5"}, {12080, "8.7"}, {12090, "8.8"}, {13000, "9.0"}, {13010, "9.1"}, {13020, "9.2"}, {0, 0}};
    static const char *dv;
    static int done, told, ver;
    int i;
    if (!done) {
        done = 1;
        hw.DriverGetVersion(&ver);
        for (i = 0; tab[i].cuda; i++)
            if (ver >= tab[i].cuda)
                dv = tab[i].ptx;
        if (ver >= 13030)
            dv = 0; /* (newer than the table) */
        if (getenv("MCUDA_PTXVER") && strlen(getenv("MCUDA_PTXVER")) == 3)
            dv = getenv("MCUDA_PTXVER");
    }
    /* MCUDA_PTXDOWN=1: every text under the version the driver reads, no message (a 13.0-driver pod: kernels that use
       nothing of PTX 9.1, nwc's, load; what the older ptxas does not know, it says) */
    if (dv && getenv("MCUDA_PTXDOWN") && strcmp(getenv("MCUDA_PTXDOWN"), "0")) {
        for (i = 0; i < J->ntext; i++) {
            char *p = J->texts[i].p, *v = p ? strstr(p, "\n.version ") : 0;
            if (v && v - p <= 256 && strcspn(v + 10, "\n") == 3 && strncmp(v + 10, dv, 3) > 0)
                memcpy(v + 10, dv, 3);
        }
        return;
    }
    if (!dv || told)
        return;
    for (i = 0; i < J->ntext; i++) {
        const char *p = J->texts[i].p, *v = p ? strstr(p, "\n.version ") : 0, *need = "a newer";
        int k;
        if (!v || v - p > 256 || strcspn(v + 10, "\n") != 3 || strncmp(v + 10, dv, 3) <= 0)
            continue;
        for (k = 0; tab[k].cuda; k++)
            if (!strncmp(v + 10, tab[k].ptx, 3)) {
                static char b[16];
                snprintf(b, sizeof b, "%d.%d", tab[k].cuda / 1000, tab[k].cuda % 1000 / 10);
                need = b;
                break;
            }
        told = 1;
        fprintf(stderr, "mcuda: fatal: the driver (CUDA %d.%d) reads PTX up to %s, the kernels are PTX %.3s: they need a driver of CUDA %s or "
                "newer (a host with a newer driver; MCUDA_LOAD_SOFT=1: try anyway)\n", ver / 1000, ver % 1000 / 10, dv, v + 10, need);
        fflush(stderr);
        if (!getenv("MCUDA_LOAD_SOFT"))
            exit(1);
        return;
    }
}

/* The job through the driver's compiler and linker: the code (the link's, until it is destroyed) or an error,
   which is printed. Needs no lock. */
static int job_compile(Job *J, CUhandle *link, void **cubin, size_t *size)
{
    char log[8192];
    int opt[3], i, r, nopt = 2;
    void *val[3];
    opt[0] = 5; /* CU_JIT_ERROR_LOG_BUFFER */
    val[0] = log;
    opt[1] = 6; /* CU_JIT_ERROR_LOG_BUFFER_SIZE_BYTES */
    val[1] = (void *)(size_t)sizeof log;
    for (i = 0; i < J->ntext; i++)
        if (J->texts[i].p && strstr(J->texts[i].p, "\n\t.loc ")) {
            /* made with -g: the code keeps its source lines (nvcc's -lineinfo), for compute-sanitizer and cuda-gdb */
            opt[nopt] = 13; /* CU_JIT_GENERATE_LINE_INFO */
            val[nopt++] = (void *)(size_t)1;
            break;
        }
    log[0] = 0;
    *link = 0;
    if (job_own(J)) {
        /* our own code for it: the texts as they are (px_cubin takes the kernel's and the library's together) */
        const char **tx = (const char **)xrealloc(0, (size_t)(J->ntext + 1) * sizeof *tx);
        unsigned char *out = 0;
        char why[256];
        int n = 0;
        for (i = 0; i < J->ntext; i++)
            if (J->texts[i].p)
                tx[n++] = J->texts[i].p;
        why[0] = 0;
        {
            /* MCUDA_SASS_REFUSE=TEXT[,TEXT..] (checking the fallback's path, or a workaround for kernels our code gets
               wrong): a kernel whose name has any TEXT in it refused as if our code had no instruction for it */
            const char *rf = getenv("MCUDA_SASS_REFUSE"), *e;
            int hit = 0;
            for (; rf && *rf && !hit; rf = *e ? e + 1 : e) {
                char t[128];
                size_t l;
                e = rf + strcspn(rf, ", ");
                l = (size_t)(e - rf) < sizeof t - 1 ? (size_t)(e - rf) : sizeof t - 1;
                memcpy(t, rf, l), t[l] = 0;
                hit = l && strstr(J->kname, t);
            }
            if (hit) {
                snprintf(why, sizeof why, "MCUDA_SASS_REFUSE (%s)", J->kname);
                r = -1;
            } else {
                jit_enter();
                r = hw_sass_cubin(tx, n, &out, size, why);
                jit_leave();
            }
        }
        free(tx);
        if (r >= 0) {
            free(J->own);
            J->own = out;
            *cubin = out;
            return 0;
        }
        /* A kernel our code refuses: the driver's compiler makes it (kept in the cache under our key all the same: we
           refuse the same text again). MCUDA_SASS_STRICT=1: stop instead, the instruction named. */
        {
            static int strict = -1;
            if (strict < 0)
                strict = getenv("MCUDA_SASS_STRICT") && atoi(getenv("MCUDA_SASS_STRICT"));
            if (strict) {
                fprintf(stderr, "mcuda: fatal: %s: no code of our own for it: %s (MCUDA_SASS=driver: the driver's compiler for the program)\n", J->kname, why);
                fflush(stderr);
                exit(1);
            }
            sass_fallback(J->kname, why);
        }
        if ((r = hw_enter())) /* (a precompile worker of our code has no context until it needs the driver's compiler) */
            return r;
    }
    if (hw_dry_on) /* (the driver compiles nothing in a dry run) */
        return HW_DRY_SKIP;
    jit_enter();
    job_check_version(J);
    r = hw.LinkCreate((unsigned)nopt, opt, val, link);
    if (r)
        fprintf(stderr, "mcuda: %s: the driver's linker does not start (error %d)\n", J->kname, r);
    for (i = 0; !r && i < J->ntext; i++) {
        r = hw.LinkAddData(*link, 1 /* CU_JIT_INPUT_PTX */, J->texts[i].p, J->texts[i].len + 1, J->tname[i], 0, 0, 0);
        if (r == 222 /* CUDA_ERROR_UNSUPPORTED_PTX_VERSION */ && !getenv("MCUDA_NOPTXVER")) {
            /* An older driver than the compiler wrote for (580 knows PTX 9.0, sm_120's text says 9.1): the text again
               under the version the driver names. What of it the older ptxas does not know, it says. */
            char *cur = strstr(log, "current version is '"), *v = strstr(J->texts[i].p, "\n.version ");
            if (cur && v && v - J->texts[i].p < 256) {
                size_t n = strcspn(cur + 20, "'"), m = strcspn(v + 10, "\n");
                if (n && n == m) {
                    memcpy(v + 10, cur + 20, n);
                    r = hw.LinkAddData(*link, 1, J->texts[i].p, J->texts[i].len + 1, J->tname[i], 0, 0, 0);
                }
            }
        }
        if (r)
            fprintf(stderr, "mcuda: %s: the driver does not take the PTX of %s (error %d)\n%s\n", J->kname, J->tname[i], r, log);
    }
    if (!r) {
        r = hw.LinkComplete(*link, cubin, size);
        if (r)
            fprintf(stderr, "mcuda: %s: linking failed (error %d)\n%s\n", J->kname, r, log);
    }
    jit_leave();
    return r;
}

/* A kernel of its unit's text and the device library's or the globals' (ufsm: 268 of 2424, each expf or erff that is
   no instruction, each __constant__ table) was linked, and a linked kernel has more registers than the same code as
   one program (job_whole). The texts become one: the library and the globals first, then the unit's without its
   .extern lines for what they define. Only that shape: two units' texts stay apart, their own names being their own.
   If the driver will not have the one text, the kernel is linked as before (job_unmerge).
   MCUDA_MERGE=0: off (and with MCUDA_WHOLE=0, which wants the linker). */
static int merge_defined(const Job *J, const char *name, size_t n)
{
    int i;
    for (i = 1; i < J->ntext; i++) {
        const char *t = J->texts[i].p, *q = t;
        while ((q = strstr(q, name)) != 0) {
            const char *l = q;
            int c0 = q > t ? (unsigned char)q[-1] : ' ', c1 = (unsigned char)q[n];
            if (memcmp(q, name, n) == 0 && !idc(c0) && !idc(c1)) {
                while (l > t && l[-1] != '\n')
                    l--;
                if (strncmp(l, ".visible ", 9) == 0)
                    return 1;
            }
            q += n;
        }
    }
    return 0;
}

static void job_merge(Job *J)
{
    static int on = -1;
    Str m;
    const char *t, *b, *l;
    int i;
    if (on < 0) {
        const char *e = getenv("MCUDA_MERGE"), *w = getenv("MCUDA_WHOLE");
        on = !(e && e[0] && atoi(e) == 0) && !(w && w[0] && atoi(w) == 0);
    }
    if (!on || J->r || J->merged || J->ntext < 2 || J->ntext > 3)
        return;
    for (i = 1; i < J->ntext; i++)
        if (!J->texts[i].p || (J->texts[i].p != J->lib.p && J->texts[i].p != J->data.p))
            return;
    t = J->texts[0].p;
    b = strstr(t, ".address_size");
    if (!b || !(b = strchr(b, '\n')))
        return;
    b++;
    memset(&m, 0, sizeof m);
    put(&m, t, (size_t)(b - t));
    for (i = 1; i < J->ntext; i++) {
        const char *q = strstr(J->texts[i].p, ".address_size");
        if (!q || !(q = strchr(q, '\n'))) {
            free(m.p);
            return;
        }
        puts_(&m, q + 1);
        puts_(&m, "\n");
    }
    for (l = b; *l;) {
        const char *e = strchr(l, '\n');
        size_t len = e ? (size_t)(e + 1 - l) : strlen(l);
        int drop = 0;
        if (strncmp(l, ".extern ", 8) == 0) {
            /* its name: a function's, before its parameters (after the value's, if it has one); a variable's, before [ or ; */
            const char *q = l + 8, *end = l + len, *nb, *ne;
            if (strncmp(q, ".func ", 6) == 0) {
                q += 6;
                while (q < end && *q == ' ')
                    q++;
                if (q < end && *q == '(') {
                    while (q < end && *q != ')')
                        q++;
                    q++;
                }
                while (q < end && *q == ' ')
                    q++;
                nb = q;
                while (q < end && idc((unsigned char)*q))
                    q++;
                ne = q;
            } else {
                ne = l;
                while (ne < end && *ne != '[' && *ne != ';')
                    ne++;
                nb = ne;
                while (nb > l && idc((unsigned char)nb[-1]))
                    nb--;
            }
            if (ne > nb && ne - nb < 400) {
                char name[400];
                memcpy(name, nb, (size_t)(ne - nb));
                name[ne - nb] = 0;
                drop = merge_defined(J, name, (size_t)(ne - nb));
            }
        }
        if (!drop)
            put(&m, l, len);
        l += len;
    }
    J->text0 = J->texts[0];
    J->ntext0 = J->ntext;
    J->texts[0] = m;
    J->texts[0].len = strlen(m.p);
    J->texts[0].cap = 1;
    J->ntext = 1;
    J->merged = 1;
}

/* the texts as they were, for the linker */
static void job_unmerge(Job *J)
{
    if (!J->merged)
        return;
    fprintf(stderr, "mcuda: %s: linked from its %d texts instead\n", J->kname, J->ntext0);
    free(J->texts[0].p);
    J->texts[0] = J->text0;
    J->ntext = J->ntext0;
    J->merged = 0;
    job_path(J);
}

/* Whether the kernel is loaded as a whole program (cuModuleLoadDataEx on its PTX) instead of linked: a kernel that moves registers
   between its warps with setmaxnreg. The driver's linker compiles every text relocatable, and ptxas then drops each setmaxnreg
   (C7504 "ignored to maintain compatibility across compilation units"; the kernel keeps the registers it needs at its smallest, 8
   for a test kernel of .maxnreg 96 instead of 96); compiled whole, they stay. Only a kernel of one text can be (2294 of the 2570
   kernels of ufsm, every conv_bwd_w_f4ws_k among them); one that also needs the device library or globals is linked, and said so.
   Such a module is not in mcuda's cache (the driver gives no machine code back), the driver's own compute cache keeps it. */
static int job_whole(const Job *J)
{
    int i, any = 0;
    if (job_own(J))
        return 0; /* (job_compile makes the code) */
    for (i = 0; i < J->ntext; i++)
        any |= J->texts[i].p && strstr(J->texts[i].p, "setmaxnreg") != 0;
    if (any && J->ntext > 1)
        fprintf(stderr, "mcuda: %s: its setmaxnreg are dropped (it is linked from %d texts: device library or globals)\n", J->kname, J->ntext);
    /* Every kernel of one text, since 2026-11-28: the linker's way gives a kernel more registers than the same text
       gets as a program (ufsm's conv1_to_mx_t_k<half, 7, 8>: 92, whole 64, as ptxas -O3 gives it), and with them
       fewer threads at a time: its head backward-data 1.86 -> 1.18 ms on an RTX PRO 4000 (sm_120), with nvcc's text
       1.60 -> 0.96. MCUDA_WHOLE=0: only those with setmaxnreg, as before. */
    {
        static int all = -1;
        if (all < 0) {
            const char *e = getenv("MCUDA_WHOLE");
            all = e && e[0] ? atoi(e) != 0 : 1;
        }
        any |= all;
    }
    return any && J->ntext == 1;
}

/* MCUDA_DUMP=DIR: the texts of every kernel that is loaded (with MCUDA_PRECOMPILE: of every kernel, and nothing is
   compiled), DIR/KERNEL.N.ptx. Returns whether it is set. */
static int job_dump(Job *J)
{
    const char *d = getenv("MCUDA_DUMP");
    int j;

    if (!d || !d[0])
        return 0;
    for (j = 0; j < J->ntext; j++) {
        char fn[1400];
        FILE *f;
        sprintf(fn, "%.900s/%.250s.%d.ptx", d, J->kname, j);
        f = fopen(fn, "w");
        if (f) {
            fwrite(J->texts[j].p, 1, J->texts[j].len, f);
            fclose(f);
        }
    }
    return 1;
}

/* Kernel `item` of module mod, loaded: K->module and K->f, or K->err. Lock held. */
/* MCUDA_KLOG=FILE: the name of every kernel a process loads (from the cache or compiled), a line each, appended by one
   write: parallel processes can share the file. A test suite records which kernels each test runs, and warms just those
   (MCUDA_PRECOMPILE_ONLY=@FILE). */
/* ---- MCUDA_SPEC=N ----
   Off unless asked for (SPEC_DEFAULT 0; MCUDA_SPEC=3 is what was measured). What it gives where a program runs
   long: ufsm's bench_f4conv on an RTX 5060 Ti, 62 timings, geomean 0.916 of the times without and 0.912 of
   nvcc's (the head's weight gradient 2.89 -> 2.20 ms, the stride-2 backward data of 8 -> 16 channels 6.9 -> 2.7,
   every hash the same); a training step of bench_l0_ring 1.10 -> 1.02 s once it has settled. What it costs at the
   start: a few hundred modules compiled behind the program and loaded in its launches, and the launches that try
   them wait for the device; bench_l0_ring's first 3 steps were between 1.04 and 1.8 s each, and of 30 steps the
   mean was between 1.03 and 1.6. A run of minutes does not get that back, so it is not the default.
   A kernel launched N times (not only in a row: SPEC_PEND sets of values are counted at a time) with the same
   integer arguments and the same block and grid (those its text reads) gets a second module with those values written into its text as constants: ld.param becomes mov, %ntid.x a
   number. The driver's compiler then folds what hangs on them: loops whose counts were arguments are unrolled,
   divisions by a stride become shifts, tests of a mode flag go. The arguments are taken as 32-bit words, those
   that an integer ld.param of the text reads: a record passed by value is its fields (ufsm's gnp_t, split_t), a
   size_t two words, of which the high one has to be 0 (an address stays a parameter, however often it comes
   again). Floats stay parameters. Up to SPEC_MAXV sets of values per kernel; a word seen with more than
   SPEC_DISTINCT values (a step's seed) is left a parameter. The texts go through the cache like any other. A text
   the driver does not take is forgotten and the kernel stays as it was. */
#define SPEC_MAXW 250            /* words of arguments looked at; then block x y z, grid x y z */
#define SPEC_NW (SPEC_MAXW + 6)
#define SPEC_MAXV 8
#define SPEC_DISTINCT 8
#define SPEC_PEND 8              /* sets of values that are being counted */
#define SPEC_NOVEL 3
#define SPEC_DEFAULT 0
#define SPEC_TRIAL 4             /* timed launches of each before a copy is kept */
typedef struct {
    unsigned char on[SPEC_NW];   /* the words that are constants */
    unsigned val[SPEC_NW];
} SpecKey;
typedef struct {
    SpecKey key;
    Kern K;                      /* the copy being compiled or tried */
    Kern B;                      /* the best copy so far (has): what the launches run */
    int has;
    unsigned maxdyn, bmaxdyn;
    int state;                   /* 1 a copy loaded and being tried, 2 failed, 3 a copy being compiled behind the program,
                                    4 compiled: loaded when next wanted, 6 settled */
    int step, cap;               /* which copy: 0 the values alone, then with spec_caps[step - 1] registers at most */
    int bcap;                    /* (the best one's) */
    int trial;                   /* launches still to be timed: the best so far and the copy take turns */
    double tg, tv;               /* the least time of each */
    unsigned long hits;
} SpecVar;
typedef struct {
    unsigned char live[SPEC_NW]; /* the words not yet seen to change too often */
    unsigned nlive;
    unsigned seen[SPEC_NW][SPEC_DISTINCT];
    unsigned char nseen[SPEC_NW];
    SpecKey pend[SPEC_PEND];     /* sets of values launched with lately, and how often each (a network's layers take
                                    turns in one kernel: "the same as last time" would never come) */
    unsigned pn[SPEC_PEND];
    unsigned npend, pclock;
    int lastnew, novrun;         /* the one word that had a new value at the last launch, and for how many running */
    SpecVar v[SPEC_MAXV];
    int nv;
    unsigned long launches, hits;
} SpecSt;
static int spec_capv;            /* ... and at most so many registers a thread (0: as many as the driver gives) */
static const SpecKey *spec_cur;  /* kload: the texts made over with these */
static const Kern *spec_gen;     /* ... of this kernel (its parameters' places) */
static unsigned long spec_made, spec_failed, spec_slower;

/* The registers of a thread are tuned the same way. A kernel's threads share the registers of their processor, and
   one that holds many values runs fewer threads at a time: ufsm's gn_silu_bwd_apply_mx_k<4> keeps in 69 registers
   what nvcc's text reads from shared memory again (46), 0.89 ms where with ".maxnreg 48" it takes 0.77. What the
   right number is the device says: after the copy with the values, copies of at most SPEC_CAPS registers are
   tried against the best so far, and the fastest stays. Kernels that set their registers themselves are left.
   SPEC_FREE is the other way: a kernel written __launch_bounds__(n, blocks) is tried without the blocks, which is
   how the driver's compiler is told its registers (ufsm's conv_bwd_w_f8_k of 288 threads and 2 blocks: 94, and at
   94 it puts the 24 accumulators and some 20 more in memory, 3.53 ms a step of bench_f4conv's "wgrad stem 4 -> 32"
   on an RTX PRO 4000; with all the registers it wants, 164, and one block a processor, 2.87; nvcc 2.80).
   MCUDA_SPEC_CAPS=0: no caps tried. */
#define SPEC_FREE (-1)
static const int spec_caps[] = {SPEC_FREE, 64, 48};
#define SPEC_NCAPS ((int)(sizeof spec_caps / sizeof spec_caps[0]))
static int spec_capson(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("MCUDA_SPEC_CAPS");
        on = !(v && v[0] == '0');
    }
    return on;
}

/* A copy is not always the faster code: with a count known the driver's compiler unrolls further, and a kernel that
   then wants more registers runs fewer threads at a time (ufsm's loss_grad_k: 1.08 ms as it is, 1.20 made over).
   So each copy is tried where it runs: its next 2 x SPEC_TRIAL launches wait for the device before and after and
   take turns between the kernel as it is and the copy, and the copy is kept if its least time is under the
   other's (by SPEC_KEEP). The launches are the program's own, with its data; nothing is run twice.
   MCUDA_SPEC_TUNE=0: every copy is kept. */
#define SPEC_KEEP 0.98
static int spec_tune(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("MCUDA_SPEC_TUNE");
        on = !(v && v[0] == '0');
    }
    return on;
}

static int spec_after(void)
{
    static int n = -1;
    if (n < 0) {
        const char *v = getenv("MCUDA_SPEC");
        n = v && v[0] ? atoi(v) : SPEC_DEFAULT;
        if (n < 0)
            n = 0;
    }
    return n;
}

/* An integer ld.param of kernel kn at l (the line's first word): its parameter, the offset in it, the bytes read
   and whether they are signed; the register and its end. 0 if the line is not one. */
static int spec_ldparam(const char *l, const char *le, const char *pat, size_t plen, int *k, long *off, int *bytes, int *sgn,
                        const char **reg, const char **rege)
{
    const char *ty, *tye, *x, *r, *re, *c;
    if (strncmp(l, "ld.param.", 9) != 0 || (x = strstr(l, pat)) == 0 || x >= le)
        return 0;
    ty = l + 9;
    for (tye = ty; *tye && *tye != ' ' && *tye != '\t'; tye++)
        ;
    if (tye - ty < 2 || tye - ty > 3 || (ty[0] != 'u' && ty[0] != 's' && ty[0] != 'b'))
        return 0;
    *bytes = atoi(ty + 1) / 8;
    if (*bytes != 1 && *bytes != 2 && *bytes != 4 && *bytes != 8)
        return 0;
    *sgn = ty[0] == 's';
    for (r = tye; *r == ' ' || *r == '\t'; r++)
        ;
    for (re = r; *re && *re != ',' && re < le; re++)
        ;
    if (*re != ',' || re - r > 40 || r[0] != '%')
        return 0;
    c = x + plen;
    if (*c < '0' || *c > '9')
        return 0;
    *k = (int)strtol(c, (char **)&c, 10);
    *off = 0;
    if (*c == '+')
        *off = strtol(c + 1, (char **)&c, 10);
    if (*c != ']' || *off < 0)
        return 0;
    /* (the register as wide as the value written into it: %r 32 bits, %rd 64) */
    if ((*bytes == 8) != (r[1] == 'r' && r[2] == 'd') || r[1] != 'r')
        return 0;
    *reg = r;
    *rege = re;
    return 1;
}

/* The kernel's parameters from its text: where each one's words are, which words an integer ld.param reads (1; 2
   the high half of 64 bits), and whether the block's and the grid's sizes are read. */
static void spec_params(Kern *K, const Job *J)
{
    char pat[340];
    int i, np = 0, k, bytes, sgn;
    long off;
    size_t plen;
    const char *e = 0, *q, *reg, *rege;
    unsigned nw = 0;
    unsigned short pw[256], pn[256];
    sprintf(pat, ".entry %.300s(", J->kname);
    for (i = 0; i < J->ntext; i++) {
        const char *t = J->texts[i].p, *h = t;
        if (!t)
            continue;
        if (strstr(t, "maxnreg"))
            K->nocap = 1;
        if (strstr(t, ".minnctapersm"))
            K->hasmin = 1;
        if (strstr(t, "%ntid."))
            K->dims |= 1;
        if (strstr(t, "%nctaid."))
            K->dims |= 2;
        while (!e && (h = strstr(h, pat)) != 0) {
            const char *c = h + strlen(pat);
            const char *end = strchr(c, ')');
            if (end && end[1] != ';')
                e = c; /* (the definition, not the declaration ahead of it) */
            h = c;
        }
    }
    if (!e)
        return;
    for (q = e; *q && *q != ')' && np < 256;) {
        const char *pp = strstr(q, ".param"), *end = strchr(q, ')'), *stop, *br, *t;
        unsigned size;
        if (!pp || !end || pp > end)
            break;
        for (stop = pp + 6; stop < end && *stop != ','; stop++)
            ;
        /* .param .u64 name   .param .align 8 .b8 name[24] */
        br = (const char *)memchr(pp, '[', (size_t)(stop - pp));
        for (t = pp + 6; t < stop && !(t[0] == '.' && (t[1] == 'u' || t[1] == 's' || t[1] == 'b' || t[1] == 'f') && t[2] >= '0' && t[2] <= '9'); t++)
            ;
        size = t < stop ? (unsigned)atoi(t + 2) / 8 : 8;
        if (br)
            size *= (unsigned)atoi(br + 1);
        pw[np] = (unsigned short)nw;
        pn[np] = (unsigned short)(size / 4); /* (whole words: a short's or a byte's parameter stays one) */
        if (nw + size / 4 > SPEC_MAXW)
            pn[np] = 0;
        nw += pn[np];
        np++;
        q = stop;
    }
    K->np = np;
    K->nw = (int)nw;
    K->pw = (unsigned short *)xrealloc(0, (size_t)(2 * np + 1) * sizeof *K->pw);
    memcpy(K->pw, pw, (size_t)np * sizeof *pw);
    memcpy(K->pw + np, pn, (size_t)np * sizeof *pn);
    K->pty = (unsigned char *)xrealloc(0, (size_t)nw + 1);
    memset(K->pty, 0, (size_t)nw + 1);
    sprintf(pat, "[%.300s_param_", J->kname);
    plen = strlen(pat);
    for (i = 0; i < J->ntext; i++) {
        const char *c = J->texts[i].p;
        while (c && (c = strstr(c, "ld.param.")) != 0) {
            const char *le = strchr(c, '\n');
            if (!le)
                le = c + strlen(c);
            if (spec_ldparam(c, le, pat, plen, &k, &off, &bytes, &sgn, &reg, &rege) && k < np && (unsigned long)(off + bytes + 3) / 4 <= pn[k]) {
                unsigned w = pw[k] + (unsigned)(off / 4);
                if (!K->pty[w])
                    K->pty[w] = 1;
                if (bytes == 8 && off % 4 == 0)
                    K->pty[w + 1] = 2;
                else if (bytes == 8) /* (not on a word: both stay) */
                    K->pty[w] = K->pty[w + 1] = K->pty[w + 2] = 3;
            }
            c = le;
        }
    }
    for (i = 0; i < (int)nw; i++)
        if (K->pty[i] == 3)
            K->pty[i] = 0;
}

/* The job's texts with the key's values in them. */
static void spec_apply(Job *J, const SpecKey *key, const Kern *G, int cap)
{
    static const char *dimname[6] = {"%ntid.x", "%ntid.y", "%ntid.z", "%nctaid.x", "%nctaid.y", "%nctaid.z"};
    char pat[340], ent[340];
    size_t plen;
    int i, inent = 0;
    sprintf(pat, "[%.300s_param_", J->kname);
    sprintf(ent, ".entry %.300s(", J->kname);
    plen = strlen(pat);
    for (i = 0; i < J->ntext; i++) {
        const char *t = J->texts[i].p, *c = t;
        Str o;
        int changed = 0;
        if (!t)
            continue;
        memset(&o, 0, sizeof o);
        while (*c) {
            const char *nl = strchr(c, '\n'), *le = nl ? nl + 1 : c + strlen(c), *l = c, *x, *reg, *rege;
            int done = 0, d, k, bytes, sgn;
            long off;
            while (*l == ' ' || *l == '\t')
                l++;
            if (cap && !inent && c == l && le - c > 2 && le[-2] != ';' && strstr(c, ent) && strstr(c, ent) < le)
                inent = 1; /* (the kernel's definition: what stands before its body) */
            else if (cap == SPEC_FREE && inent == 1 && !strncmp(l, ".minnctapersm", 13)) {
                c = le; /* (the line is left out) */
                changed = 1;
                continue;
            } else if (cap && inent == 1 && *l == '{') {
                if (cap != SPEC_FREE) {
                    char line[40];
                    sprintf(line, ".maxnreg %d\n", cap);
                    puts_(&o, line);
                }
                inent = 2;
                changed = 1;
            }
            if (spec_ldparam(l, le, pat, plen, &k, &off, &bytes, &sgn, &reg, &rege) && k < G->np &&
                (unsigned long)(off + bytes + 3) / 4 <= G->pw[G->np + k]) {
                unsigned w = G->pw[k] + (unsigned)(off / 4), sh = (unsigned)(off % 4) * 8;
                char line[200];
                if (bytes == 8 && sh == 0 && key->on[w] && key->on[w + 1]) {
                    sprintf(line, "\tmov.b64 %.*s, 0x%08x%08x;\n", (int)(rege - reg), reg, key->val[w + 1], key->val[w]);
                    puts_(&o, line);
                    done = changed = 1;
                } else if (bytes <= 4 && sh + (unsigned)bytes * 8 <= 32 && key->on[w]) {
                    unsigned v = key->val[w] >> sh;
                    if (bytes < 4) {
                        v &= (1u << (bytes * 8)) - 1;
                        if (sgn && (v >> (bytes * 8 - 1) & 1))
                            v |= ~0u << (bytes * 8);
                    }
                    sprintf(line, "\tmov.b32 %.*s, 0x%x;\n", (int)(rege - reg), reg, v);
                    puts_(&o, line);
                    done = changed = 1;
                }
            }
            if (!done) {
                const char *from = c;
                for (x = c; x < le; x++) {
                    if (*x != '%' || x[1] != 'n')
                        continue;
                    for (d = 0; d < 6; d++) {
                        size_t dl = strlen(dimname[d]);
                        if (key->on[SPEC_MAXW + d] && strncmp(x, dimname[d], dl) == 0 && !isid((unsigned char)x[dl])) {
                            char num[24];
                            put(&o, from, (size_t)(x - from));
                            sprintf(num, "%u", key->val[SPEC_MAXW + d]);
                            puts_(&o, num);
                            from = x + dl;
                            x = from - 1;
                            changed = 1;
                            break;
                        }
                    }
                }
                put(&o, from, (size_t)(le - from));
            }
            c = le;
        }
        if (!changed) {
            free(o.p);
            continue;
        }
        if (J->texts[i].cap)
            free(J->texts[i].p);
        J->texts[i] = o;
        if (!J->texts[i].cap)
            J->texts[i].cap = 1;
    }
    job_path(J);
}

static void klog(const Item *it)
{
    static int fd = -2;
    char line[1100];
    int n;
    if (fd == -2) {
        const char *f = getenv("MCUDA_KLOG");
        fd = f && f[0] ? open(f, O_WRONLY | O_APPEND | O_CREAT, 0666) : -1;
    }
    if (fd < 0 || it->len > 1000)
        return;
    memcpy(line, it->name, (size_t)it->len);
    line[it->len] = '\n';
    n = write(fd, line, (size_t)it->len + 1);
    (void)n;
}

/* A kernel whose PTX cannot be made or compiled (a device function that nothing defines, PTX the driver rejects) is a build error,
   not a run-time condition: the launch fails every time, and a program that only latches launch errors (ufsm's KCHECK, read at the
   next nn_check) went on with unwritten buffers (11-27: four_tab_k's sincospi with no double sinpi in the device library; the
   message was on stderr, the test failed on garbage). So the process stops here, with the kernel's name. MCUDA_LOAD_SOFT=1 keeps
   CUDA's rule instead (the launch returns the error; a warning says so). Out of memory while loading is not this case. */
static void load_fatal(const char *kname, int r)
{
    const char *v = getenv("MCUDA_LOAD_SOFT");
    if (v && v[0] && v[0] != '0') {
        fprintf(stderr, "mcuda: warning: %s cannot be loaded (error %d); MCUDA_LOAD_SOFT: its launches return the error\n", kname, r);
        return;
    }
    fprintf(stderr, "mcuda: fatal: kernel %s cannot be loaded (error %d, the reason above); stopping (MCUDA_LOAD_SOFT=1: return the error)\n",
            kname, r);
    fflush(stderr);
    abort();
}

/* (sk: the texts made over with these values, of kernel gen, and cap registers at most; drop: the lock is let go
   while the driver compiles and loads, for the thread that makes copies behind the program) */
static double now(void);
#include "../../sass/sass.h"
#include "sxrun.h"

/* MCUDA_KLOAD_TIMES=1: where the kernels' loads went (at exit): making the text, reading the cache, the driver's load, the rest */
static double kt_prep, kt_read, kt_load, kt_rest, kt_facts;
static unsigned long kt_n;
static void kt_print(void)
{
    fprintf(stderr, "mcuda: %lu kernels loaded: text %.3f s, cache read %.3f s, driver load %.3f s, rest %.3f s, facts %.3f s\n", kt_n,
            kt_prep, kt_read, kt_load, kt_rest, kt_facts);
}
static int kt_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("MCUDA_KLOAD_TIMES");
        on = e && e[0] && e[0] != '0';
        if (on)
            atexit(kt_print);
    }
    return on;
}
static void kload_x(Kern *K, int mod, int item, const SpecKey *sk, const Kern *gen, int cap, int drop)
{
    double kt0 = kt_on() ? now() : 0, kt1 = 0;
    Job J;
    int j, r;
    void *image = 0, *cubin = 0;
    size_t size = 0;
    CUhandle link = 0;
    double t0;
    int whole, lockfd = -1, built;

    K->tried = 1;
    K->mod = mod;
    K->item = item;
    if (!sk)
        klog(&mods[mod].items[item]);
    job_prep(&J, mod, item);
    r = J.r;
    if (!r && sk)
        spec_apply(&J, sk, gen, cap);
    else if (!r && spec_after())
        spec_params(K, &J);
    if (kt0)
        kt1 = now(), kt_prep += kt1 - kt0, kt_n++;
    built = r; /* (the kernel's text cannot be made: a device function nothing defines, 218) */
    job_dump(&J);
    if (!r && getenv("MCUDA_SUBST")) { /* MCUDA_SUBST=DIR: DIR/KERNEL.N.ptx, where there is one, in place of text N */
        for (j = 0; j < J.ntext; j++) {
            char fn[1400];
            FILE *f;
            long n;
            char *t;
            sprintf(fn, "%.900s/%.250s.%d.ptx", getenv("MCUDA_SUBST"), J.kname, j);
            f = fopen(fn, "r");
            if (!f)
                continue;
            fseek(f, 0, SEEK_END);
            n = ftell(f);
            fseek(f, 0, SEEK_SET);
            t = (char *)xrealloc(0, (size_t)n + 1);
            n = (long)fread(t, 1, (size_t)n, f);
            t[n] = 0;
            fclose(f);
            if (J.texts[j].cap)
                free(J.texts[j].p);
            J.texts[j].p = t;
            J.texts[j].len = (size_t)n;
            J.texts[j].cap = 1;
            J.have_path = 0;
            fprintf(stderr, "mcuda: %s: text %d from %s\n", J.kname, j, fn);
        }
    }
    if (drop)
        hw_unlock();
    whole = !r && job_whole(&J);
    if (whole) {
        char log[8192];
        int opt[2] = {5 /* CU_JIT_ERROR_LOG_BUFFER */, 6 /* CU_JIT_ERROR_LOG_BUFFER_SIZE_BYTES */};
        void *val[2];
        val[0] = log;
        val[1] = (void *)(size_t)sizeof log;
        log[0] = 0;
        t0 = now();
        jit_enter();
        job_check_version(&J);
        r = hw.ModuleLoadDataEx(&K->module, J.texts[0].p, 2, opt, val);
        jit_leave();
        if (r)
            fprintf(stderr, "mcuda: %s: the driver does not compile its PTX as a whole program (error %d)\n%s\n", J.kname, r, log);
        if (r && r != 2 && J.merged) {
            job_unmerge(&J);
            whole = 0;
            r = 0;
        } else if (r && r != 2 /* (out of memory: not the text's fault) */)
            built = r;
        else if (verbose())
            fprintf(stderr, "mcuda: %s: compiled by the driver's compiler as a whole program (setmaxnreg) in %.2f s\n", J.kname, now() - t0);
    }
    if (!whole && !r && J.have_path) {
        image = cache_read(J.path, &size);
        if (!image && (lockfd = cache_lock(J.path)) >= 0)
            image = cache_read(J.path, &size); /* (made while this waited) */
    }
    if (kt0 && image) {
        double t = now();
        kt_read += t - kt1, kt1 = t;
    }
    if (image) {
        r = hw.ModuleLoadData(&K->module, image);
        if (kt0) {
            double t = now();
            kt_load += t - kt1, kt1 = t;
        }
        if (r == 2) { /* (out of memory: the code is good - kept in the cache, the load fails as out of memory, not
                         compiled again and the cache's copy thrown away) */
            fprintf(stderr, "mcuda: %s: no memory to load its %lu bytes of code (error 2); the cached code kept\n", J.kname,
                    (unsigned long)size);
            free(image);
            image = 0;
        } else if (r) { /* a file that is not what it should be */
            free(image);
            image = 0;
            remove(J.path);
            r = 0;
        } else if (verbose())
            fprintf(stderr, "mcuda: %s: from %s (%s)\n", J.kname, J.path, job_own(&J) ? "code of our own" : "the driver's compiler's code");
    }
    if (!r && !image && !whole) {
        t0 = now();
        r = job_compile(&J, &link, &cubin, &size);
        if (r == HW_DRY_SKIP) /* (a dry run: a handle, nothing cached) */
            r = hw.ModuleLoadData(&K->module, "");
        else if (r && r != 2)
            built = r;
        else if (!r) {
            r = hw.ModuleLoadData(&K->module, cubin);
            if (r)
                fprintf(stderr, "mcuda: %s: the driver does not load what it compiled (error %d)\n", J.kname, r);
            if (!r && J.have_path)
                cache_write(J.path, cubin, size);
            if (!r && verbose())
                fprintf(stderr, "mcuda: %s: compiled %s in %.2f s, %lu bytes of PTX in %d texts, %lu of code\n", J.kname,
                        job_own(&J) ? "by our own code generator" : "by the driver's compiler", now() - t0, (unsigned long)J.bytes, J.ntext,
                        (unsigned long)size);
        }
        if (link)
            hw.LinkDestroy(link);
    }
    cache_unlock(J.path, lockfd);
    if (drop)
        hw_lock();
    free(image);
    if (verbose() && (locals_slots || locals_fwds)) {
        fprintf(stderr, "mcuda: %s: %lu locals in registers, %lu loads taken from the store before\n", J.kname, locals_slots, locals_fwds);
        locals_slots = locals_fwds = 0;
    }
    if (!r) {
        r = hw.ModuleGetFunction(&K->f, K->module, J.kname);
        if (r)
            fprintf(stderr, "mcuda: %s: not in its own module (error %d)\n", J.kname, r);
        else if (hw_see_kernel) { /* (a card that is made up: hw.h) */
            const char **tx = (const char **)xrealloc(0, (size_t)(J.ntext + 1) * sizeof *tx);
            int n = 0;
            for (j = 0; j < J.ntext; j++)
                if (J.texts[j].p)
                    tx[n++] = J.texts[j].p;
            nv_seen(K->module, K->f, J.kname, tx, n);
            free(tx);
        }
    }
    if (!r && J.nkg) {
        CUdeviceptr gt = 0, *addr = (CUdeviceptr *)xrealloc(0, (size_t)J.nkg * sizeof *addr);
        size_t gtb = 0;
        for (j = 0; !r && j < J.nkg; j++) {
            r = glob_dev(J.kg[j]);
            addr[j] = globs[J.kg[j]].dev[hw_cur()];
        }
        if (!r)
            r = hw.ModuleGetGlobal(&gt, &gtb, K->module, "__mcuda_gt");
        if (!r)
            r = hw.MemcpyHtoD(gt, addr, (size_t)J.nkg * sizeof *addr);
        if (r)
            fprintf(stderr, "mcuda: %s: the table of its device globals: error %d\n", J.kname, r);
        free(addr);
    }
    if (!r && J.nkc) {
        int d = hw_cur();
        K->kc = (int *)xrealloc(0, (size_t)J.nkc * sizeof *K->kc);
        K->kcd = (CUdeviceptr *)xrealloc(0, (size_t)J.nkc * sizeof *K->kcd);
        for (j = 0; !r && j < J.nkc; j++) {
            Glob *G = &globs[J.kc[j]];
            size_t gb = 0;
            r = glob_dev(J.kc[j]);
            if (!r)
                r = hw.ModuleGetGlobal(&K->kcd[j], &gb, K->module, G->devname);
            if (r) {
                fprintf(stderr, "mcuda: %s: its copy of __constant__ %s: error %d\n", J.kname, G->name, r);
                break;
            }
            K->kc[j] = J.kc[j];
            if (G->ncc[d] == G->capcc[d]) {
                G->capcc[d] = G->capcc[d] ? 2 * G->capcc[d] : 16;
                G->cc[d] = (CUdeviceptr *)xrealloc(G->cc[d], (size_t)G->capcc[d] * sizeof *G->cc[d]);
            }
            G->cc[d][G->ncc[d]++] = K->kcd[j];
        }
        K->nkc = r ? 0 : J.nkc;
        K->kcinit = !r;
    }
    if (r && K->module) {
        hw.ModuleUnload(K->module);
        K->module = 0;
        K->f = 0;
    }
    if (!r && sx_mode() && !sk && !J.nkg && !J.nkc)
        sx_prepare(K, &J);
    else if (!r && sx_mode() && getenv("MCUDA_SUPER_LOG") && atoi(getenv("MCUDA_SUPER_LOG")) > 2)
        fprintf(stderr, "mcuda: super: %s: not searched (%s%s%s%s)\n", J.kname, sk ? "a copy " : "", whole ? "whole " : "", J.nkg ? "globals " : "",
                J.nkc ? "constants" : "");
    job_free(&J);
    if (kt0 && kt1)
        kt_rest += now() - kt1;
    K->err = r;
    if (built && !sk)
        load_fatal(J.kname, built);
}

static void kload(Kern *K, int mod, int item)
{
    kload_x(K, mod, item, spec_cur, spec_gen, spec_capv, 0);
}

/* ---- MCUDA_PRECOMPILE=N ----
   The program's first use of the device becomes this instead: every kernel of the program (MCUDA_PRECOMPILE_ONLY=
   TEXT: those with TEXT in their names; =@FILE: those named in FILE, e.g. a test's MCUDA_KLOG) that the cache does not hold goes through the driver's compiler, N at
   a time, and into the cache; then the program ends. For a build to pay for what the first run would. */
typedef struct {
    int mod, item;
    long size;
} PreJob;
static PreJob *pre_list;
static int pre_n, pre_next;
static int pre_part, pre_parts; /* this process does the kernels pre_part (mod pre_parts) of the list; 0 parts: all */
static unsigned long pre_seen, pre_made, pre_bad;

/* (largest first: the big conv kernels take 20-90 s each in the driver's compiler and decide the wall time when one
   of them starts last; MCUDA_PRECOMPILE_FIFO=1: the modules' order as before) */
static int pre_cmp(const void *a, const void *b)
{
    const PreJob *x = (const PreJob *)a, *y = (const PreJob *)b;
    if (x->size != y->size)
        return x->size < y->size ? 1 : -1;
    return x->mod != y->mod ? x->mod - y->mod : x->item - y->item;
}

/* A kernel that is loaded whole: compiled when loaded, and the driver keeps it in its own cache (CUDA_CACHE_PATH):
   loaded here once, and a mark left in mcuda's cache so that the next precompile does not load it again. 1: the
   driver did not take a text made of several (job_merge), and the kernel is to be linked from them. */
static int pre_quiet; /* (the background of MCUDA_SPEC: nothing said) */
static int pre_whole(Job *J)
{
    char mark[1200], log[4096];
    int opt[2] = {5, 6}, r;
    void *val[2];
    CUhandle mod = 0;
    double t0 = now();
    if (hw_dry_on) /* (the driver compiles nothing in a dry run, and the mark would say it had) */
        return 0;
    if (J->have_path) {
        sprintf(mark, "%.1100s.whole", J->path);
        if (access(mark, R_OK) == 0)
            return 0;
    }
    val[0] = log;
    val[1] = (void *)(size_t)sizeof log;
    log[0] = 0;
    jit_enter();
    job_check_version(J);
    r = hw.ModuleLoadDataEx(&mod, J->texts[0].p, 2, opt, val);
    jit_leave();
    if (!r) {
        hw.ModuleUnload(mod);
        if (J->have_path)
            cache_write(mark, "", 0);
        if (!pre_quiet)
            fprintf(stderr, "mcuda: %s: compiled in %.2f s, %lu bytes of PTX, as a whole program\n", J->kname, now() - t0, (unsigned long)J->bytes);
    } else
        fprintf(stderr, "mcuda: %s: the driver does not compile its PTX as a whole program (error %d)\n%s\n", J->kname, r, log);
    if (r && r != 2 && J->merged) {
        job_unmerge(J);
        return 1;
    }
    hw_lock();
    if (r)
        pre_bad++;
    else
        pre_made++;
    hw_unlock();
    return 0;
}

/* A kernel that is linked: its code into mcuda's cache, unless it is there. */
static int pre_link(Job *J)
{
    CUhandle link = 0;
    void *cubin = 0;
    size_t size = 0;
    double t0;
    int r, lockfd = cache_lock(J->path);
    if (access(J->path, R_OK) == 0) { /* (another process made it while this waited) */
        cache_unlock(J->path, lockfd);
        return 0;
    }
    t0 = now();
    r = job_compile(J, &link, &cubin, &size);
    if (!r)
        cache_write(J->path, cubin, size);
    cache_unlock(J->path, lockfd);
    if (r == HW_DRY_SKIP)
        return 0;
    if (link)
        hw.LinkDestroy(link);
    hw_lock();
    if (r)
        pre_bad++;
    else
        pre_made++;
    hw_unlock();
    if (!r && !pre_quiet)
        fprintf(stderr, "mcuda: %s: compiled in %.2f s, %lu bytes of PTX, %lu of code\n", J->kname, now() - t0, (unsigned long)J->bytes,
                (unsigned long)size);
    return r;
}

/* MCUDA_PRECOMPILE_ONLY=@FILE: the kernels named in FILE, one mangled name a line (as MCUDA_KLOG writes them) */
static char *only_text;
static const char **only_names;
static int only_n;

static int only_load(const char *path)
{
    FILE *f = fopen(path, "rb");
    long n;
    int cap = 0;
    char *p, *e;
    if (!f) {
        fprintf(stderr, "mcuda: MCUDA_PRECOMPILE_ONLY: cannot read %s\n", path);
        return -1;
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    only_text = (char *)xrealloc(0, (size_t)(n > 0 ? n : 0) + 1);
    n = (long)fread(only_text, 1, (size_t)(n > 0 ? n : 0), f);
    fclose(f);
    only_text[n > 0 ? n : 0] = 0;
    for (p = only_text; *p; p = e) {
        e = strchr(p, '\n');
        if (e)
            *e++ = 0;
        else
            e = p + strlen(p);
        while (*p == ' ' || *p == '\t' || *p == '\r')
            p++;
        {
            size_t l = strlen(p);
            while (l && (p[l - 1] == ' ' || p[l - 1] == '\t' || p[l - 1] == '\r'))
                p[--l] = 0;
            if (!l)
                continue;
        }
        if (only_n == cap) {
            cap = cap ? cap * 2 : 64;
            only_names = (const char **)xrealloc((void *)only_names, (size_t)cap * sizeof *only_names);
        }
        only_names[only_n++] = p;
    }
    return 0;
}

static int only_has(const Item *it)
{
    int k;
    for (k = 0; k < only_n; k++)
        if ((int)strlen(only_names[k]) == it->len && memcmp(only_names[k], it->name, (size_t)it->len) == 0)
            return 1;
    return 0;
}

static void pre_collect(void)
{
    const char *only = getenv("MCUDA_PRECOMPILE_ONLY"), *fifo = getenv("MCUDA_PRECOMPILE_FIFO");
    int m, k, cap = 0, list = only && only[0] == '@';
    if (list && only_load(only + 1) != 0)
        return;
    for (m = 0; m < nmods; m++) {
        index_mod(m);
        for (k = 0; k < mods[m].nitems; k++) {
            const Item *it = &mods[m].items[k];
            if (it->kind != IT_ENTRY)
                continue;
            if (list) {
                if (!only_has(it))
                    continue;
            } else if (only && only[0]) {
                char nm[300];
                sprintf(nm, "%.*s", it->len < 290 ? it->len : 290, it->name);
                if (!strstr(nm, only))
                    continue;
            }
            if (pre_n == cap) {
                cap = cap ? cap * 2 : 256;
                pre_list = (PreJob *)xrealloc(pre_list, (size_t)cap * sizeof *pre_list);
            }
            pre_list[pre_n].mod = m;
            pre_list[pre_n].item = k;
            pre_list[pre_n++].size = (long)(it->e - it->b);
        }
    }
    if (!(fifo && fifo[0] == '1'))
        qsort(pre_list, (size_t)pre_n, sizeof *pre_list, pre_cmp);
}

static void *pre_worker(void *arg)
{
    (void)arg;
    if (hw_enter())
        return 0;
    for (;;) {
        Job J;
        int have = 0;
        hw_lock();
        while (pre_parts && pre_next < pre_n && pre_next % pre_parts != pre_part)
            pre_next++; /* (another process's) */
        if (pre_next < pre_n) {
            job_prep(&J, pre_list[pre_next].mod, pre_list[pre_next].item);
            pre_next++;
            pre_seen++;
            have = 1;
        }
        hw_unlock();
        if (!have)
            break;
        if (J.r)
            pre_bad++;
        else if (job_dump(&J))
            ;
        else if (job_whole(&J) && !pre_whole(&J))
            ;
        else if (J.have_path && access(J.path, R_OK) != 0)
            pre_link(&J);
        job_free(&J);
    }
    return 0;
}

/* The driver compiles one whole program at a time in a process (cuModuleLoadData: a core busy, whatever the threads),
   and most kernels are loaded whole now: N at a time is N processes, this program started again N times, each taking
   every N-th kernel of the list (MCUDA_PRECOMPILE_PART=k/N, set here) in one thread, with a context of its own; they
   say what they did down a pipe. MCUDA_PRECOMPILE_THREADS=1: N threads in this process, as before. */
static int pre_spawn(int n, double t0)
{
    char *argv[256], *buf = 0, part[64], fdv[32];
    size_t len = 0, cap = 0;
    int fd[2], k, na = 0, st, c;
    unsigned long seen = 0, made = 0, bad = 0, a, b, d;
    FILE *f = fopen("/proc/self/cmdline", "rb"), *in;
    pid_t pid[64];
    posix_spawn_file_actions_t acts;
    if (!f)
        return 0;
    while ((c = fgetc(f)) != EOF) {
        if (len + 2 > cap) {
            cap = 2 * cap + 256;
            buf = (char *)xrealloc(buf, cap);
        }
        buf[len++] = (char)c;
    }
    fclose(f);
    if (!len)
        return 0;
    buf[len] = 0;
    {
        size_t i = 0;
        while (i < len && na < 255) {
            argv[na++] = buf + i;
            i += strlen(buf + i) + 1;
        }
        argv[na] = 0;
    }
    if (pipe(fd) != 0)
        return 0;
    sprintf(fdv, "%d", fd[1]);
    setenv("MCUDA_PRECOMPILE_FD", fdv, 1);
    posix_spawn_file_actions_init(&acts);
    posix_spawn_file_actions_addclose(&acts, fd[0]);
    for (k = 0; k < n; k++) {
        /* (this process only waits from here on: its environment may as well be the child's. posix_spawn, not fork: Windows) */
        sprintf(part, "%d/%d", k, n);
        setenv("MCUDA_PRECOMPILE_PART", part, 1);
        if (posix_spawn(&pid[k], "/proc/self/exe", &acts, 0, argv, environ) != 0)
            pid[k] = 0, bad++;
    }
    close(fd[1]);
    in = fdopen(fd[0], "r");
    while (in && fscanf(in, "%lu %lu %lu", &a, &b, &d) == 3) {
        seen += a;
        made += b;
        bad += d;
    }
    for (k = 0; k < n; k++)
        if (pid[k] > 0 && (waitpid(pid[k], &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) > 1))
            bad++; /* (one that died: counted, so that the whole says it failed) */
    fprintf(stderr, "mcuda: %lu kernels, %lu compiled, %lu failed, %.1f s\n", seen, made, bad, now() - t0);
    fflush(stderr);
    _exit(bad ? 1 : 0);
    return 1;
}

/* __mcuda_precompile (mcuda.h): the kernels of one module record that the caches do not hold, those of index part (mod
   parts) in the module's list largest first, compiled here, in this thread, as MCUDA_PRECOMPILE's workers do: into
   mcuda's cache, or (kernels loaded whole) into the driver's. The driver compiles one program at a time in a process, so a
   program with a large module at run time (a JIT's) starts itself again `parts` times, each child calling this with its
   part, and launches after they finish. Returns the kernels of its part (those found in a cache too); -1 without a device. */
static int mod_of(struct __mcuda_module *m);
/* MCUDA_SASS=own on a GPU our code is for (own_arch): precompiling needs no context */
static int pre_own(void)
{
    const char *e = getenv("MCUDA_SASS");
    if (!e || strcmp(e, "own") || hw_open())
        return 0;
    return own_arch();
}
int __mcuda_precompile(struct __mcuda_module *m, int part, int parts)
{
    PreJob *L = 0;
    int n = 0, cap = 0, k, mi, made = 0;
    /* (our own code generator needs no context: a worker that makes only ours starts in milliseconds, not the tenths of a
       second of the driver's lock and 300 MB of the GPU a context takes; job_compile makes one if it falls back) */
    if (!m || parts < 1 || part < 0 || part >= parts || (pre_own() ? hw_open() : hw_enter()))
        return -1;
    hw_lock();
    mi = mod_of(m);
    index_mod(mi);
    for (k = 0; k < mods[mi].nitems; k++) {
        const Item *it = &mods[mi].items[k];
        if (it->kind != IT_ENTRY)
            continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 256;
            L = (PreJob *)xrealloc(L, (size_t)cap * sizeof *L);
        }
        L[n].mod = mi;
        L[n].item = k;
        L[n++].size = (long)(it->e - it->b);
    }
    hw_unlock();
    if (n > 1)
        qsort(L, (size_t)n, sizeof *L, pre_cmp);
    for (k = part; k < n; k += parts) {
        Job J;
        hw_lock();
        job_prep(&J, L[k].mod, L[k].item);
        hw_unlock();
        if (!J.r && !job_dump(&J)) {
            made++;
            if (job_whole(&J))
                pre_whole(&J);
            else if (J.have_path && access(J.path, R_OK) != 0)
                pre_link(&J);
        }
        job_free(&J);
    }
    free(L);
    return made;
}

/* __mcuda_precompile_pending (mcuda.h): the kernels of the module that __mcuda_precompile would compile, counted
   as it decides (its text in mcuda's cache, or the mark of one loaded whole) */
int __mcuda_precompile_pending(struct __mcuda_module *m)
{
    int k, mi, n = 0;
    if (!m || hw_enter())
        return -1;
    hw_lock();
    mi = mod_of(m);
    index_mod(mi);
    for (k = 0; k < mods[mi].nitems; k++) {
        Job J;
        char mark[1200];
        if (mods[mi].items[k].kind != IT_ENTRY)
            continue;
        job_prep(&J, mi, k);
        if (!J.r) {
            if (job_whole(&J))
                sprintf(mark, "%.1100s.whole", J.path);
            n += !J.have_path || access(job_whole(&J) ? mark : J.path, R_OK) != 0;
        }
        job_free(&J);
    }
    hw_unlock();
    return n;
}

void hw_precompile(int n)
{
    pthread_t th[64];
    int i, made = 0;
    double t0 = now();
    const char *pt = getenv("MCUDA_PRECOMPILE_PART"), *thr = getenv("MCUDA_PRECOMPILE_THREADS");
    if (n > 64)
        n = 64;
    if (pt && sscanf(pt, "%d/%d", &pre_part, &pre_parts) == 2 && pre_parts > 0)
        n = 1;
    else {
        pre_parts = 0;
        if (n > 1 && !(thr && thr[0] == '1') && !getenv("MCUDA_DUMP"))
            pre_spawn(n, t0); /* (does not come back if it could start them) */
    }
    hw_lock();
    take();
    pre_collect();
    hw_unlock();
    for (i = 0; i < n - 1; i++)
        if (pthread_create(&th[made], 0, pre_worker, 0) == 0)
            made++;
    pre_worker(0);
    for (i = 0; i < made; i++)
        pthread_join(th[i], 0);
    if (pre_parts && getenv("MCUDA_PRECOMPILE_FD")) {
        char line[96];
        int n2 = sprintf(line, "%lu %lu %lu\n", pre_seen, pre_made, pre_bad);
        if (write(atoi(getenv("MCUDA_PRECOMPILE_FD")), line, (size_t)n2) < 0)
            pre_bad++;
    } else
        fprintf(stderr, "mcuda: %lu kernels, %lu compiled, %lu failed, %.1f s\n", pre_seen, pre_made, pre_bad, now() - t0);
    fflush(stderr);
    _exit(pre_bad ? 1 : 0);
}

/* The module record m as a module here. Lock held. */
static int mod_of(struct __mcuda_module *m)
{
    Mod *M;
    take();
    M = (Mod *)m->handle;
    if (!M || M < mods || M >= mods + nmods || M->m != m) {
        hw_unlock();
        __mcuda_register(m);
        hw_lock();
        take();
        M = (Mod *)m->handle;
    }
    return (int)(M - mods);
}

/* Kernel `kernel` as module m launches it, loaded; 0 and an error number if there is none or it fails. Lock held. */
static Kern *kern_get(struct __mcuda_module *m, const char *kernel, int *err)
{
    int mod = mod_of(m), len = (int)strlen(kernel), v, j;
    Kern *K;
    index_mod(mod);
    v = lookup(&mods[mod], kernel, len);
    if (v <= 0 || mods[mod].items[v - 1].kind != IT_ENTRY) {
        /* not a kernel of the unit that launches it: of the first other unit that defines one of this name */
        v = 0;
        for (j = 0; j < nkdefs && !v; j++)
            if (kdefs[j].len == len && memcmp(kdefs[j].name, kernel, (size_t)len) == 0 && kdefs[j].mod != mod) {
                index_mod(kdefs[j].mod);
                v = lookup(&mods[kdefs[j].mod], kernel, len);
                if (v > 0 && mods[kdefs[j].mod].items[v - 1].kind == IT_ENTRY)
                    mod = kdefs[j].mod;
                else
                    v = 0;
            }
        if (!v) {
            *err = 98; /* cudaErrorInvalidDeviceFunction */
            return 0;
        }
    }
    K = &mods[mod].kern[v - 1];
    if (hw_cur()) { /* (the thread's device is not 0) */
        if (!K->more)
            K->more = (Kern *)calloc(HW_MAXDEV, sizeof *K->more);
        if (!K->more) {
            *err = 2; /* cudaErrorMemoryAllocation */
            return 0;
        }
        K = &K->more[hw_cur()];
    }
    if (!K->tried)
        kload(K, mod, v - 1);
    *err = K->err;
    return K->err ? 0 : K;
}

/* ---- launching ---- */

typedef struct {
    const char *kernel; /* the address of the name is the key: the compiler passes a constant */
    struct __mcuda_module *m;
    int dev;            /* the device whose module f is in */
    CUhandle f;
    Kern *K;            /* (its __constant__ copies) */
    unsigned maxdyn;
    unsigned long calls; /* MCUDA_PROFILE: launches, and the seconds they ran */
    double secs;
    double least;        /* the shortest launch after the first (a card shared with other programs: the sum is theirs too) */
    double first;        /* the first launch, which loads the code: not in secs */
    void *spec;          /* MCUDA_SPEC: its SpecSt */
    int fmask;           /* what every launch must have in common (facts.h); 0: nothing */
    unsigned fact[7];
} Fn;
static Fn *fns;
static unsigned nfns, capfns;

static Fn *fn_get(struct __mcuda_module *m, const char *kernel, int *err)
{
    unsigned h, i;
    Kern *g;
    Fn *f;
    int v = 0, dev = hw_cur();
    if (capfns) {
        h = (unsigned)(((size_t)kernel >> 3) * 2654435761U) & (capfns - 1);
        for (i = h; fns[i].kernel; i = (i + 1) & (capfns - 1))
            if (fns[i].kernel == kernel && fns[i].m == m && fns[i].dev == dev)
                return &fns[i];
    }
    g = kern_get(m, kernel, err);
    if (!g)
        return 0;
    if (2 * (nfns + 1) > capfns) {
        Fn *old = fns;
        unsigned oc = capfns;
        capfns = capfns ? 2 * capfns : 256;
        fns = (Fn *)xrealloc(0, capfns * sizeof *fns);
        memset(fns, 0, capfns * sizeof *fns);
        for (i = 0; i < oc; i++)
            if (old[i].kernel) {
                h = (unsigned)(((size_t)old[i].kernel >> 3) * 2654435761U) & (capfns - 1);
                while (fns[h].kernel)
                    h = (h + 1) & (capfns - 1);
                fns[h] = old[i];
            }
        free(old);
    }
    h = (unsigned)(((size_t)kernel >> 3) * 2654435761U) & (capfns - 1);
    while (fns[h].kernel)
        h = (h + 1) & (capfns - 1);
    f = &fns[h];
    f->f = g->f;
    f->K = g;
    f->kernel = kernel;
    f->m = m;
    f->dev = dev;
    hw.FuncGetAttribute(&v, 8 /* MAX_DYNAMIC_SHARED_SIZE_BYTES */, f->f);
    f->maxdyn = (unsigned)v;
    {
        /* (the unit that defines it: not always the launching one), read from where its definition starts: from the start of
           the unit's text, a JIT's module of 4850 kernels (57 MB) spent 70 s in this search over a program's first launches */
        const double ft = kt_on() ? now() : 0;
        const int len = (int)strlen(kernel), k = lookup(&mods[g->mod], kernel, len);
        f->fmask = mcuda_facts(k > 0 && mods[g->mod].items[k - 1].b ? mods[g->mod].items[k - 1].b : mods[g->mod].m->ptx, kernel, f->fact);
        if (ft)
            kt_facts += now() - ft;
    }
    nfns++;
    return f;
}

/* __mcuda_load (mcuda.h): the kernels loaded as by their first launches, before any of them runs */
int __mcuda_load(struct __mcuda_module *m, const char *const *kernels, int n)
{
    int i, e = 0, done = 0;
    if (!m || n < 0 || (n && !kernels) || hw_enter())
        return -1;
    hw_lock();
    for (i = 0; i < n; i++)
        if (kernels[i] && kern_get(m, kernels[i], &e))
            done++;
    hw_unlock();
    return done;
}

int __mcuda_local_bytes(struct __mcuda_module *m, const char *kernel)
{
    Kern *K;
    int e = 0, v = -1;
    if (!m || !kernel || hw_enter())
        return -1;
    hw_lock();
    K = kern_get(m, kernel, &e);
    if (!K || !K->f || hw.FuncGetAttribute(&v, 3, K->f)) /* (CU_FUNC_ATTRIBUTE_LOCAL_SIZE_BYTES) */
        v = -1;
    hw_unlock();
    return v;
}

static void spec_report(void)
{
    unsigned i;
    int j;
    unsigned long n = 0, hits = 0, all = 0;
    for (i = 0; i < capfns; i++)
        if (fns[i].kernel && fns[i].spec) {
            SpecSt *S = (SpecSt *)fns[i].spec;
            all += S->launches;
            hits += S->hits;
            for (j = 0; j < S->nv; j++)
                n += S->v[j].has && S->v[j].state != 2;
        }
    fprintf(stderr, "mcuda: MCUDA_SPEC: %lu sets of arguments run a copy made for them (%lu copies loaded, %lu not taken by the driver, %lu tried and no faster), %lu of %lu launches ran one\n",
            n, spec_made, spec_failed, spec_slower, hits, all);
}

/* The copy is compiled behind the program, which goes on launching the kernel as it is: one thread takes the texts
   in turn and has the driver compile each in a context of its own (pre_whole, pre_link: into the driver's cache
   or mcuda's, as a precompile does); the launch after that loads it from there, which is quick. Without it a
   launch stood still for
   the compile, 0.1 to 20 s a kernel the first time a program ran. MCUDA_SPEC_SYNC=1: compiled in the launch, as
   before (and what a program that wants its copies at once sets: cuda/tests/cuda/spec). */
#define SPEC_Q 256
static struct {
    SpecSt *S;
    Kern *K;
    int v, dev;
} spec_q[SPEC_Q];
static unsigned spec_qh, spec_qt;
static int spec_busy, spec_stop, spec_thread;
static pthread_mutex_t spec_qlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t spec_qcond = PTHREAD_COND_INITIALIZER;

static int spec_sync(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("MCUDA_SPEC_SYNC");
        on = v && v[0] && v[0] != '0';
    }
    return on;
}

static void *spec_worker(void *arg)
{
    (void)arg;
    for (;;) {
        SpecSt *S;
        Kern *K;
        static CUhandle ctx[HW_MAXDEV];
        static char noctx[HW_MAXDEV];
        Job J;
        int v, dev, ok;
        pthread_mutex_lock(&spec_qlock);
        spec_busy = 0;
        pthread_cond_broadcast(&spec_qcond);
        while (spec_qh == spec_qt && !spec_stop)
            pthread_cond_wait(&spec_qcond, &spec_qlock);
        if (spec_stop) {
            pthread_mutex_unlock(&spec_qlock);
            return 0;
        }
        S = spec_q[spec_qh % SPEC_Q].S;
        K = spec_q[spec_qh % SPEC_Q].K;
        v = spec_q[spec_qh % SPEC_Q].v;
        dev = spec_q[spec_qh % SPEC_Q].dev;
        spec_qh++;
        spec_busy = 1;
        pthread_mutex_unlock(&spec_qlock);
        /* A context of the thread's own on the launch's device: the driver lets no kernel be launched in a context
           while a text is compiled in it (ufsm's bench_l0_ring, compiled in the program's context by this thread:
           6.4 s a step for as long as there were copies to make, 1.1 with them made), and what is compiled in
           another context is in the caches all the same. Without one (the device's memory, or its mode) the
           copy is compiled in the launch that wants it. */
        if (dev < 0 || dev >= HW_MAXDEV || hw_set_device(dev))
            continue;
        if (!ctx[dev] && !noctx[dev]) {
            typedef int (*Create)(CUhandle *, unsigned, CUdevice);
            Create create = (Create)hw_entry("cuCtxCreate_v2");
            if (!create || create(&ctx[dev], 0, hw_devs[dev]) != 0) {
                ctx[dev] = 0;
                noctx[dev] = 1;
            }
        }
        hw_lock();
        ok = S->v[v].state == 3;
        if (ok && noctx[dev]) {
            S->v[v].state = 4;
            ok = 0;
        }
        if (ok) {
            job_prep(&J, K->mod, K->item);
            if (!J.r)
                spec_apply(&J, &S->v[v].key, K, S->v[v].cap);
        }
        hw_unlock();
        if (!ok)
            continue;
        if (!J.r && hw.CtxSetCurrent(ctx[dev]) == 0) {
            if (job_whole(&J) && !pre_whole(&J))
                ;
            else if (J.have_path && access(J.path, R_OK) != 0)
                pre_link(&J);
        }
        hw_lock();
        if (S->v[v].state == 3)
            S->v[v].state = !J.r ? 4 : S->v[v].step == 0 && !S->v[v].has ? 2 : 6;
        job_free(&J);
        hw_unlock();
    }
}

/* the program ends: no compile is left half done in the driver */
static void spec_drain(void)
{
    pthread_mutex_lock(&spec_qlock);
    spec_stop = 1;
    pthread_cond_broadcast(&spec_qcond);
    while (spec_busy)
        pthread_cond_wait(&spec_qcond, &spec_qlock);
    pthread_mutex_unlock(&spec_qlock);
}

static int spec_enqueue(SpecSt *S, Kern *K, int v, int dev)
{
    int ok = 0;
    pthread_mutex_lock(&spec_qlock);
    if (!spec_thread) {
        pthread_t th;
        /* The driver's compiler is a library of its own, which the driver opens at its first compile and which
           says then what is to be done when the program ends. Opened by that thread, that came after
           spec_drain and ran before it: the program ended, the library put its things away, and the thread was
           still in it (ufsm's bench_s2b: an abort or a SIGSEGV at the end of 4 runs of 6 whose kernels were
           all in the cache, so that the thread's was the first compile). So it is opened here, first; where
           it cannot be, the copies are compiled in the launches. */
        if (!dlopen("libnvidia-ptxjitcompiler.so.1", RTLD_NOW | RTLD_GLOBAL)) {
            spec_thread = -1;
            pthread_mutex_unlock(&spec_qlock);
            return 0;
        }
        pre_quiet = 1;
        spec_busy = 1;
        if (pthread_create(&th, 0, spec_worker, 0) == 0) {
            pthread_detach(th);
            spec_thread = 1;
            atexit(spec_drain);
        } else {
            spec_busy = 0;
            spec_thread = -1;
        }
    }
    if (spec_thread > 0 && !spec_stop && spec_qt - spec_qh < SPEC_Q) {
        spec_q[spec_qt % SPEC_Q].S = S;
        spec_q[spec_qt % SPEC_Q].K = K;
        spec_q[spec_qt % SPEC_Q].v = v;
        spec_q[spec_qt % SPEC_Q].dev = dev;
        spec_qt++;
        ok = 1;
        pthread_cond_broadcast(&spec_qcond);
    }
    pthread_mutex_unlock(&spec_qlock);
    return ok;
}

/* What the launches of V's values run when no copy is being tried: the best copy, or the kernel as it is. */
static Kern *spec_best(Fn *f, SpecSt *S, SpecVar *V, unsigned **maxdyn)
{
    if (!V->has)
        return f->K;
    V->hits++;
    S->hits++;
    *maxdyn = &V->bmaxdyn;
    return &V->B;
}

/* After a copy has been tried (or could not be): the next one of V's is compiled behind the program, if there is one. */
static void spec_next(Fn *f, SpecSt *S, SpecVar *V)
{
    V->state = 6;
    if (V->K.module && !(V->has && V->B.module == V->K.module) && !V->K.nkc)
        hw.ModuleUnload(V->K.module); /* (the copy that was tried and not kept) */
    memset(&V->K, 0, sizeof V->K);
    if (!spec_capson() || !spec_tune() || f->K->nocap || V->step >= SPEC_NCAPS)
        return;
    V->cap = spec_caps[V->step++];
    if (V->cap == SPEC_FREE && !f->K->hasmin) { /* (nothing to take away) */
        if (V->step >= SPEC_NCAPS)
            return;
        V->cap = spec_caps[V->step++];
    }
    if (spec_sync()) {
        V->state = 4; /* (compiled in the launch that next has these values) */
        return;
    }
    V->state = 3;
    if (!spec_enqueue(S, f->K, (int)(V - S->v), f->dev))
        V->state = 6;
}

/* The copy V of f's kernel for the arguments it has its key from: loaded (compiled, unless a cache has it). */
static Kern *spec_load(Fn *f, SpecSt *S, SpecVar *V, unsigned **maxdyn, SpecVar **timed)
{
    Kern *K = f->K;
    int v = 0;
    double t0 = now();
    if (!V->K.f) {
        if (V->state == 4 && !spec_sync()) {
            /* (the compiler is busy with another copy: this one is loaded at a later launch, which does not wait) */
            if (pthread_mutex_trylock(&jit_mu))
                return spec_best(f, S, V, maxdyn);
            pthread_mutex_unlock(&jit_mu);
        }
        memset(&V->K, 0, sizeof V->K);
        spec_cur = &V->key;
        spec_gen = K;
        spec_capv = V->cap;
        kload(&V->K, K->mod, K->item);
        spec_cur = 0;
        spec_capv = 0;
        if (V->K.err) {
            spec_failed++;
            if (verbose())
                fprintf(stderr, "mcuda: MCUDA_SPEC: %s: the driver does not take the text with its arguments in it (error %d); it stays as it is\n", f->kernel, V->K.err);
            memset(&V->K, 0, sizeof V->K);
            if (V->step == 0 && !V->has) {
                V->state = 2;
                return K;
            }
            spec_next(f, S, V);
            return spec_best(f, S, V, maxdyn);
        }
    }
    V->state = 1;
    V->tg = V->tv = 1e30;
    spec_made++;
    hw.FuncGetAttribute(&v, 8 /* MAX_DYNAMIC_SHARED_SIZE_BYTES */, V->K.f);
    V->maxdyn = (unsigned)v;
    if (verbose())
        fprintf(stderr, "mcuda: MCUDA_SPEC: %s: %u words made constants, %d registers at most (0: as the kernel says, -1: as many as it wants), %.2f s\n", f->kernel, S->nlive, V->cap, now() - t0);
    if (!spec_tune()) {
        /* (untried: it is the best) */
        V->B = V->K;
        V->bmaxdyn = V->maxdyn;
        V->bcap = V->cap;
        V->has = 1;
        V->state = 6;
        return spec_best(f, S, V, maxdyn);
    }
    V->trial = 2 * SPEC_TRIAL - 1; /* (this launch is the copy's first) */
    *timed = V;
    *maxdyn = &V->maxdyn;
    return &V->K;
}

/* Word w is a parameter from here on, with the other half of its 64 bits, and the copies that fixed it are no use. */
static void spec_gone(SpecSt *S, const Kern *K, SpecKey *cur, int w)
{
    int lo = w < SPEC_MAXW && K->pty[w] == 2 ? w - 1 : w, hi = w + 1 < K->nw && K->pty[w + 1] == 2 ? w + 1 : w, x, j;
    for (x = lo; x <= hi; x++)
        if (S->live[x]) {
            S->live[x] = 0;
            S->nlive--;
            cur->on[x] = 0;
            cur->val[x] = 0;
            for (j = 0; j < S->nv; j++)
                if (S->v[j].key.on[x])
                    S->v[j].state = 2;
        }
    S->npend = 0;
}

/* The launch's function: the kernel's own, or the copy made for these arguments (made now, if they have come
   spec_after() times). Lock held. */
static Kern *spec_pick(Fn *f, const unsigned grid[3], const unsigned block[3], void **args, unsigned **maxdyn, SpecVar **timed)
{
    Kern *K = f->K;
    SpecSt *S = (SpecSt *)f->spec;
    SpecKey cur;
    int k, j, w, same, nnew = 0, wnew = -1;
    static int registered;
    if (!S) {
        S = (SpecSt *)calloc(1, sizeof *S);
        if (!S)
            return K;
        f->spec = S;
        for (w = 0; w < K->nw; w++)
            if (K->pty[w])
                S->live[w] = 1, S->nlive++;
        for (k = 0; k < 6; k++)
            if (K->dims >> (k / 3) & 1)
                S->live[SPEC_MAXW + k] = 1, S->nlive++;
        if (!registered && verbose()) {
            registered = 1;
            atexit(spec_report);
        }
    }
    S->launches++;
    if (!S->nlive)
        return K;
    memset(&cur, 0, sizeof cur);
    for (k = 0; k < K->np + 6; k++) {
        int w0 = k < K->np ? K->pw[k] : SPEC_MAXW + (k - K->np), n = k < K->np ? K->pw[K->np + k] : 1;
        for (w = w0; w < w0 + n; w++) {
            unsigned v;
            int gone = 0;
            if (!S->live[w])
                continue;
            if (w < SPEC_MAXW)
                memcpy(&v, (const char *)args[k] + 4 * (w - w0), 4);
            else
                v = w < SPEC_MAXW + 3 ? block[w - SPEC_MAXW] : grid[w - SPEC_MAXW - 3];
            if (w < SPEC_MAXW && K->pty[w] == 2 && v)
                gone = 1; /* (an address) */
            else {
                for (j = 0; j < S->nseen[w] && S->seen[w][j] != v; j++)
                    ;
                if (j == S->nseen[w]) {
                    nnew++;
                    wnew = w;
                }
                if (j == S->nseen[w] && j < SPEC_DISTINCT)
                    S->seen[w][S->nseen[w]++] = v;
                else if (j == S->nseen[w])
                    gone = 1; /* (one value too many) */
            }
            if (gone) {
                spec_gone(S, K, &cur, w);
                continue;
            }
            cur.on[w] = 1;
            cur.val[w] = v;
        }
    }
    /* A step's seed or count: the one word with a value not seen before, SPEC_NOVEL launches running. It need not
       come SPEC_DISTINCT times to be known for what it is. */
    if (nnew == 1 && S->launches > 1) {
        S->novrun = S->lastnew == wnew ? S->novrun + 1 : 1;
        S->lastnew = wnew;
        if (S->novrun >= SPEC_NOVEL && S->live[wnew])
            spec_gone(S, K, &cur, wnew);
    } else if (nnew) {
        S->novrun = 0;
        S->lastnew = -1;
    }
    if (!S->nlive)
        return K;
    for (j = 0; j < S->nv; j++)
        if (memcmp(&S->v[j].key, &cur, sizeof cur) == 0) {
            SpecVar *V = &S->v[j];
            if (V->state == 2)
                return K;
            if (V->state == 4)
                return spec_load(f, S, V, maxdyn, timed);
            if (V->state == 1 && V->trial) {
                *timed = V;
                if (V->trial-- & 1)
                    return spec_best(f, S, V, maxdyn); /* (the turn of the best so far) */
                *maxdyn = &V->maxdyn;
                return &V->K;
            }
            return spec_best(f, S, V, maxdyn);
        }
    if (S->nv == SPEC_MAXV)
        return K;
    same = -1;
    for (j = 0; j < (int)S->npend; j++)
        if (memcmp(&S->pend[j], &cur, sizeof cur) == 0)
            same = j;
    if (same < 0) {
        /* a new set: in a free place, or in that of the set seen least (then the oldest) */
        if (S->npend < SPEC_PEND)
            same = (int)S->npend++;
        else {
            same = (int)(S->pclock++ % SPEC_PEND);
            for (j = 0; j < SPEC_PEND; j++)
                if (S->pn[j] < S->pn[same])
                    same = j;
        }
        S->pend[same] = cur;
        S->pn[same] = 0;
    }
    if (++S->pn[same] < (unsigned)spec_after())
        return K;
    {
        SpecVar *V = &S->v[S->nv++];
        memset(V, 0, sizeof *V);
        V->key = cur;
        S->pend[same] = S->pend[S->npend - 1];
        S->pn[same] = S->pn[S->npend - 1];
        S->npend--;
        if (!spec_sync()) {
            V->state = 3;
            if (spec_enqueue(S, K, S->nv - 1, f->dev))
                return K;
        }
        return spec_load(f, S, V, maxdyn, timed);
    }
}

/* MCUDA_PROFILE=1: every launch waits for the device before and after and its time is added up by kernel; the
   sums are printed when the program ends, the costliest first. (The waiting changes the program's own timing.) */
static int profiling(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("MCUDA_PROFILE");
        on = v && v[0] && v[0] != '0';
        if (on && atoi(v) > 1)
            on = atoi(v);
    }
    return on;
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + 1e-9 * (double)t.tv_nsec;
}

static int by_secs(const void *a, const void *b)
{
    double x = ((const Fn *)a)->secs, y = ((const Fn *)b)->secs;
    return x < y ? 1 : x > y ? -1 : 0;
}

static void profile_print(void)
{
    Fn *v;
    unsigned i, n = 0;
    double all = 0, first = 0;
    hw_lock();
    v = (Fn *)xrealloc(0, (nfns + 1) * sizeof *v);
    for (i = 0; i < capfns; i++)
        if (fns[i].kernel && fns[i].calls) {
            v[n++] = fns[i];
            all += fns[i].secs;
            first += fns[i].first;
        }
    hw_unlock();
    qsort(v, n, sizeof *v, by_secs);
    fprintf(stderr, "mcuda: %.3f s in %u kernels, and %.3f s in the first launch of each\n", all, n, first);
    for (i = 0; i < n && i < 60; i++)
        fprintf(stderr, "mcuda: %9.3f ms %5.1f%% %8lu x %8.1f us least %8.1f us first %7.2f ms  %s\n", v[i].secs * 1e3,
                all > 0 ? 100.0 * v[i].secs / all : 0.0, v[i].calls, v[i].calls > 1 ? v[i].secs * 1e6 / (double)(v[i].calls - 1) : 0.0,
                v[i].least * 1e6, v[i].first * 1e3, v[i].kernel);
    free(v);
}

/* ---- MCUDA_PROF=1: a light profiler ----
   Each launch outside a graph's capture is timed with a pair of events on its stream (no synchronisation: the
   pairs are read when the GPU is past them, or at exit), and counted by (kernel, grid, block, dynamic shared
   memory). At exit one line a record goes to MCUDA_PROF_OUT (an absolute path, appended; standard error without
   it): the kernel's symbol as in the PTX (the key -Rperf's remarks carry), its launches and time, the sizes, the
   registers and shared memory, the occupancy the sizes allow, the occupancy achieved (MCUDA_PROF=cta: each block timed
   by %globaltimer, see cta_time; each launch waited for. Else "-": no counters are read),
   and the SASS (MCUDA_SASS). A launch inside a capture is counted, not timed: a program that replays CUDA graphs
   (nwc: NWC_GRAPH=0 to time each kernel) shows only its first, captured launches here. */
typedef struct PRec {
    const char *kernel;
    unsigned grid[3], block[3], dyn;
    unsigned long launches, timed;
    double ms, minus;
    int regs, sstat, nb;
    double occ;
    double cta_ns, span_ns, thrfrac; /* MCUDA_PROF=cta: the blocks' times and the kernels' spans summed, threads a block / a processor's */
    double ph[4];                    /* MCUDA_PROF=phase: cycles before the first mark, to the last, after it (warps summed), and warps */
    struct PRec *next;
} PRec;
#define PR_HASH 1024
#define PR_PEND 512
static PRec *pr_tab[PR_HASH];
static struct {
    CUhandle e0, e1;
    PRec *r;
} pr_pend[PR_PEND];
static int pr_npend, pr_head;

static int prof_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("MCUDA_PROF");
        on = v && v[0] && v[0] != '0';
    }
    return on;
}

/* the timed launches the GPU is past (all: wait for each) added to their records; the hw lock held */
static void prof_drain(int all)
{
    while (pr_npend) {
        int k = pr_head;
        float ms = 0;
        if (all)
            hw.EventSynchronize(pr_pend[k].e1);
        else if (hw.EventQuery(pr_pend[k].e1))
            break;
        if (!hw.EventElapsedTime(&ms, pr_pend[k].e0, pr_pend[k].e1)) {
            PRec *r = pr_pend[k].r;
            r->timed++;
            r->ms += ms;
            if (r->minus <= 0 || ms * 1e3 < r->minus)
                r->minus = ms * 1e3;
        }
        hw.EventDestroy(pr_pend[k].e0);
        hw.EventDestroy(pr_pend[k].e1);
        pr_head = (pr_head + 1) % PR_PEND;
        pr_npend--;
    }
}

static void prof_print(void)
{
    const char *out = getenv("MCUDA_PROF_OUT");
    FILE *o = out && out[0] == '/' ? fopen(out, "a") : 0;
    int k, nsm = 0;
    hw_lock();
    prof_drain(1);
    if (!o)
        o = stderr;
    {
        char name[256] = "?";
        hw.DeviceGetName(name, (int)sizeof name, hw_dev);
        hw.DeviceGetAttribute(&nsm, 16, hw_dev);
        fprintf(o, "# device %s, %d multiprocessors\n", name, nsm);
    }
    fprintf(o, "#mcuda-prof v1\tkernel\tlaunches\ttotal_ms\tmin_us\tgrid\tblock\tregs\tsmem_static\tsmem_dyn\tocc_theory\t"
               "occ_achieved\tbytes\tsass\n");
    for (k = 0; k < PR_HASH; k++) {
        PRec *r;
        for (r = pr_tab[k]; r; r = r->next) {
            char ms[32], mn[32], oa[32] = "-";
            if (r->timed)
                sprintf(ms, "%.4f", r->ms * (double)r->launches / (double)r->timed), sprintf(mn, "%.2f", r->minus);
            else
                strcpy(ms, "-"), strcpy(mn, "-");
            if (r->span_ns > 0 && nsm > 0) /* MCUDA_PROF=cta: blocks resident on average, a processor's share */
                sprintf(oa, "%.3f", r->cta_ns / r->span_ns / nsm * r->thrfrac);
            fprintf(o, "mcuda-prof\t%s\t%lu\t%s\t%s\t%ux%ux%u\t%ux%ux%u\t%d\t%d\t%u\t%.3f\t%s\t-\t%s\n", r->kernel,
                    r->launches, ms, mn, r->grid[0], r->grid[1], r->grid[2], r->block[0], r->block[1], r->block[2],
                    r->regs, r->sstat, r->dyn, r->occ, oa, getenv("MCUDA_SASS") ? getenv("MCUDA_SASS") : "-");
        }
    }
    if (pt_on() == 2) {
        const char *mk = getenv("MCUDA_PROF_MARK");
        fprintf(o, "#mcuda-phase v1\tkernel\tlaunches\twarps\tpre_cyc\tmark_cyc\tpost_cyc\tmark\tsass   (mean cycles a warp)\n");
        for (k = 0; k < PR_HASH; k++) {
            PRec *r;
            for (r = pr_tab[k]; r; r = r->next)
                if (r->ph[3] > 0)
                    fprintf(o, "mcuda-phase\t%s\t%lu\t%.0f\t%.0f\t%.0f\t%.0f\t%s\t%s\n", r->kernel, r->launches, r->ph[3],
                            r->ph[0] / r->ph[3], r->ph[1] / r->ph[3], r->ph[2] / r->ph[3], mk && *mk ? mk : "mma.",
                            getenv("MCUDA_SASS") ? getenv("MCUDA_SASS") : "-");
        }
    }
    if (o != stderr)
        fclose(o);
    hw_unlock();
}

/* the record of this launch (made at its first): the hw lock held */
static PRec *prof_rec(CUhandle fh, const char *kernel, const unsigned grid[3], const unsigned block[3], unsigned dyn)
{
    static int registered;
    unsigned long h = (unsigned long)(size_t)kernel;
    PRec *r;
    int k, maxthr = 0;
    h = h * 31 + grid[0] * 7 + grid[1] * 131 + grid[2] * 1031 + block[0] * 13 + block[1] * 17 + dyn;
    for (r = pr_tab[h % PR_HASH]; r; r = r->next)
        if (r->kernel == kernel && r->dyn == dyn && !memcmp(r->grid, grid, sizeof r->grid) &&
            !memcmp(r->block, block, sizeof r->block))
            return r;
    r = (PRec *)malloc(sizeof *r);
    if (!r)
        return 0;
    memset(r, 0, sizeof *r);
    r->kernel = kernel;
    for (k = 0; k < 3; k++)
        r->grid[k] = grid[k], r->block[k] = block[k];
    r->dyn = dyn;
    hw.FuncGetAttribute(&r->regs, 4, fh);  /* CU_FUNC_ATTRIBUTE_NUM_REGS */
    hw.FuncGetAttribute(&r->sstat, 1, fh); /* CU_FUNC_ATTRIBUTE_SHARED_SIZE_BYTES */
    hw.Occupancy(&r->nb, fh, (int)(block[0] * block[1] * block[2]), dyn, 0);
    hw.DeviceGetAttribute(&maxthr, 39, hw_dev); /* threads a multiprocessor */
    r->occ = maxthr > 0 ? (double)r->nb * block[0] * block[1] * block[2] / maxthr : 0;
    r->thrfrac = maxthr > 0 ? (double)block[0] * block[1] * block[2] / maxthr : 0;
    r->next = pr_tab[h % PR_HASH];
    pr_tab[h % PR_HASH] = r;
    if (!registered) {
        registered = 1;
        atexit(prof_print);
    }
    return r;
}

/* a launch with the profiler on: timed unless the stream is being captured */
/* MCUDA_PROF=cta: the table on each device, a copy on the host, and the modules whose __mcuda_pt_<kernel> was set */
static pthread_mutex_t pt_mu = PTHREAD_MUTEX_INITIALIZER;
static CUdeviceptr pt_buf[16];
static unsigned long long *pt_host;
#define PT_MODS 8192
static struct {
    CUhandle m;
    int ok;
} pt_mods[PT_MODS];

/* whether the kernel's blocks will be recorded (its global pointing at this device's table); pt_mu held */
static int pt_ready(CUhandle module, const char *kernel)
{
    unsigned long h = (unsigned long)(size_t)module * 2654435761UL;
    int d = hw_cur(), k, n;
    CUdeviceptr gp = 0;
    size_t sz = 0;
    char name[400];
    if (!module || d < 0 || d >= 16)
        return 0;
    if (!pt_host && !(pt_host = (unsigned long long *)malloc((size_t)PT_MAX * 16)))
        return 0;
    if (!pt_buf[d] && hw.MemAlloc(&pt_buf[d], (size_t)PT_MAX * 16))
        return pt_buf[d] = 0, 0;
    for (k = (int)(h % PT_MODS), n = 0; n < PT_MODS && pt_mods[k].m; k = (k + 1) % PT_MODS, n++)
        if (pt_mods[k].m == module)
            return pt_mods[k].ok;
    if (n == PT_MODS)
        return 0;
    snprintf(name, sizeof name, "__mcuda_pt_%s", kernel);
    pt_mods[k].m = module;
    pt_mods[k].ok = !hw.ModuleGetGlobal(&gp, &sz, module, name) && sz == 8 && !hw.MemcpyHtoD(gp, &pt_buf[d], 8);
    return pt_mods[k].ok;
}

static int prof_launch(CUhandle fh, CUhandle module, const char *kernel, const unsigned grid[3], const unsigned block[3],
                       unsigned dyn, CUhandle stream, void **args)
{
    int cap = 0, r, cta = 0;
    CUhandle e0 = 0, e1 = 0;
    PRec *rec;
    unsigned long nb = (unsigned long)grid[0] * grid[1] * grid[2];
    hw_lock();
    rec = prof_rec(fh, kernel, grid, block, dyn);
    if (rec)
        rec->launches++;
    if (!rec || hw.StreamIsCapturing(stream, &cap) || cap || hw.EventCreate(&e0, 0))
        e0 = 0;
    else if (hw.EventCreate(&e1, 0)) {
        hw.EventDestroy(e0);
        e0 = 0;
    }
    hw_unlock();
    if (nb > PT_MAX)
        nb = PT_MAX;
    if (e0 && pt_on()) { /* (one launch at a time: the table is the device's) */
        pthread_mutex_lock(&pt_mu);
        cta = pt_ready(module, kernel) && !hw.MemsetD8Async(pt_buf[hw_cur()], 0, nb * 16 > 32 ? nb * 16 : 32, stream);
        if (!cta)
            pthread_mutex_unlock(&pt_mu);
    }
    if (e0)
        hw.EventRecordWithFlags(e0, stream, 0);
    r = hw.LaunchKernel(fh, grid[0], grid[1], grid[2], block[0], block[1], block[2], dyn, stream, args, 0);
    if (cta && pt_on() == 2) {
        unsigned long long ph[4] = {0, 0, 0, 0};
        int ok = !r && !hw.StreamSynchronize(stream) && !hw.MemcpyDtoH(ph, pt_buf[hw_cur()], sizeof ph);
        pthread_mutex_unlock(&pt_mu);
        if (ok) {
            int k;
            hw_lock();
            for (k = 0; k < 4; k++)
                rec->ph[k] += (double)ph[k];
            hw_unlock();
        }
    } else if (cta) {
        unsigned long long lo = ~0ULL, hi = 0;
        double sum = 0;
        unsigned long k;
        if (!r && !hw.StreamSynchronize(stream) && !hw.MemcpyDtoH(pt_host, pt_buf[hw_cur()], nb * 16))
            for (k = 0; k < nb; k++) {
                unsigned long long t0 = pt_host[2 * k], t1 = pt_host[2 * k + 1];
                if (t0 && t1 >= t0) {
                    sum += (double)(t1 - t0);
                    if (t0 < lo)
                        lo = t0;
                    if (t1 > hi)
                        hi = t1;
                }
            }
        pthread_mutex_unlock(&pt_mu);
        if (hi > lo) {
            hw_lock();
            rec->cta_ns += sum;
            rec->span_ns += (double)(hi - lo);
            hw_unlock();
        }
    }
    if (e0) {
        hw.EventRecordWithFlags(e1, stream, 0);
        hw_lock();
        if (pr_npend == PR_PEND)
            prof_drain(0);
        if (pr_npend == PR_PEND) {
            hw.EventSynchronize(pr_pend[pr_head].e1);
            prof_drain(0);
        }
        pr_pend[(pr_head + pr_npend) % PR_PEND].e0 = e0;
        pr_pend[(pr_head + pr_npend) % PR_PEND].e1 = e1;
        pr_pend[(pr_head + pr_npend) % PR_PEND].r = rec;
        pr_npend++;
        hw_unlock();
    }
    return r;
}

/* MCC_PERF_REMARKS (advisory tier): what the launch's sizes show - the last wave of blocks mostly empty (the grid's
   tail), and the blocks a multiprocessor runs held down by the shared memory the launch asks for */
static void launch_remarks(CUhandle fh, const char *kernel, const unsigned grid[3], const unsigned block[3],
                           size_t shared)
{
    int nb = 0, nb0 = 0, nsm = 0;
    unsigned long thr = (unsigned long)block[0] * block[1] * block[2], blocks, wave, waves, last;
    if (!fh || !thr || hw.Occupancy(&nb, fh, (int)thr, shared, 0) || nb <= 0 ||
        hw.DeviceGetAttribute(&nsm, 16, hw_dev) || nsm <= 0)
        return;
    blocks = (unsigned long)grid[0] * grid[1] * grid[2];
    wave = (unsigned long)nb * (unsigned long)nsm;
    waves = (blocks + wave - 1) / wave;
    last = blocks - (waves - 1) * wave;
    if (waves >= 2 && waves <= 8 && last * 2 < wave)
        perf_remark(kernel, "grid-tail", (double)(wave - last) / (double)(wave * waves), 0,
                    "%lu blocks of %lu threads in waves of %lu (%d a multiprocessor, %d multiprocessors): %lu waves, "
                    "the last %.0f%% full; fix: a grid of a whole number of waves (larger or smaller tiles, or a "
                    "persistent kernel looping over the tiles)", blocks, thr, wave, nb, nsm, waves,
                    100.0 * (double)last / (double)wave);
    if (shared && !hw.Occupancy(&nb0, fh, (int)thr, 0, 0) && nb0 > nb)
        perf_remark(kernel, "occupancy-smem", 1.0 - (double)nb / (double)nb0, 0,
                    "%lu bytes of shared memory a block (with the kernel's static): %d blocks of %lu threads run on a "
                    "multiprocessor at once where %d would without it; fix: smaller tiles, or half-precision tiles",
                    (unsigned long)shared, nb, thr, nb0);
}

int __mcuda_launch(struct __mcuda_module *m, const char *kernel, const unsigned grid[3], const unsigned block[3],
                   unsigned long shared_bytes, void *stream, void **args)
{
    Fn *f;
    Kern *SK = 0;
    unsigned *maxdyn = 0;
    CUhandle fh = 0;
    SpecVar *timed = 0;
    Kern *sxk = 0;
    int r = hw_enter(), sxl = 0;
    if (!r && (!m || !kernel))
        r = 1;
    if (!r) {
        hw_lock();
        f = fn_get(m, kernel, &r);
        if (f && f->K && f->K->sx == 1 && grid && block) {
            sxk = f->K;
            sxk->sx = 3;
        }
        if (f && f->K && f->K->sx == 2 && f->f != f->K->f && f->K->f) { /* (the search's choice) */
            int v = 0;
            f->f = f->K->f;
            hw.FuncGetAttribute(&v, 8, f->f);
            f->maxdyn = (unsigned)v;
        }
        if (f && f->fmask && grid && block)
            mcuda_facts_hold(kernel, f->fmask, f->fact, grid, block, shared_bytes);
        if (f && f->K && spec_after() && f->K->nw + f->K->dims)
            SK = spec_pick(f, grid, block, args, &maxdyn, &timed);
        else if (f)
            SK = f->K;
        if (f && SK && SK->kcinit) { /* its __constant__ copies, from the device's blocks, in the launch's stream order */
            Kern *K = SK;
            int j;
            for (j = 0; !r && j < K->nkc; j++)
                r = hw.MemcpyDtoDAsync(K->kcd[j], globs[K->kc[j]].dev[hw_cur()], globs[K->kc[j]].size, stream);
            K->kcinit = 0;
            if (r)
                f = 0;
        }
        if (f) {
            fh = SK && SK != f->K ? SK->f : f->f;
            if (!maxdyn)
                maxdyn = &f->maxdyn;
            if (shared_bytes > *maxdyn && shared_bytes < 0x7fffffffUL) {
                /* (NVIDIA's run time wants cudaFuncSetAttribute for this; here the launch asks for it) */
                if (hw.FuncSetAttribute(fh, 8, (int)shared_bytes) == 0)
                    *maxdyn = (unsigned)shared_bytes;
            }
        }
        hw_unlock();
    }
    if (!r && fh && grid && block && perf_remark_all())
        launch_remarks(fh, kernel, grid, block, (size_t)shared_bytes);
    if (!r && sxk) {
        r = sx_search(sxk, grid, block, (unsigned)shared_bytes, (CUhandle)stream, args, &sxl);
        if (r && !sxl)
            r = 0; /* (nothing run: the launch goes as without) */
        if (sxk->sx == 3)
            sxk->sx = 1; /* (not now: in a graph's capture) */
        hw_lock();
        if (sxk->sx == 2 && f->K == sxk && sxk->f && f->f != sxk->f) {
            int v = 0;
            f->f = sxk->f;
            hw.FuncGetAttribute(&v, 8, f->f);
            f->maxdyn = (unsigned)v;
        }
        hw_unlock();
    }
    if (!r && sxl) {
    } else if (!r && (profiling() || timed)) {
        static int registered;
        double t0;
        int rep, reps = profiling() > 1 && !timed ? profiling() : 1; /* (MCUDA_PROFILE=n: each launch n times, the least kept) */
        double t1;
        t0 = 1e30;
        for (rep = 0; rep < reps && !r; rep++) {
            hw.CtxSynchronize();
            t1 = now();
            r = hw.LaunchKernel(fh, grid[0], grid[1], grid[2], block[0], block[1], block[2], (unsigned)shared_bytes, stream, args, 0);
            hw.CtxSynchronize();
            t1 = now() - t1;
            if (t1 < t0)
                t0 = t1;
        }
        hw_lock();
        f = fn_get(m, kernel, &r);
        if (f && timed && timed->state == 1 && f->spec) {
            if (fh != timed->K.f) {
                if (t0 < timed->tg)
                    timed->tg = t0;
            } else if (t0 < timed->tv)
                timed->tv = t0;
            if (!timed->trial) {
                int keep = timed->tv < timed->tg * SPEC_KEEP;
                if (verbose())
                    fprintf(stderr, "mcuda: MCUDA_SPEC: %s: %.1f us the best so far (%s, %d registers), %.1f us the copy of %d: %s\n", kernel,
                            timed->tg * 1e6, timed->has ? "a copy" : "as it is", timed->has ? timed->bcap : 0, timed->tv * 1e6, timed->cap,
                            keep ? "kept" : "not kept");
                if (keep) {
                    timed->B = timed->K;
                    timed->bmaxdyn = timed->maxdyn;
                    timed->bcap = timed->cap;
                    timed->has = 1;
                } else
                    spec_slower++;
                spec_next(f, (SpecSt *)f->spec, timed);
            }
        }
        if (f && profiling()) {
            if (f->calls++) {
                f->secs += t0;
                if (f->least <= 0 || t0 < f->least)
                    f->least = t0;
            } else
                f->first = t0;
        }
        if (!registered && profiling()) {
            registered = 1;
            atexit(profile_print);
        }
        hw_unlock();
    } else if (!r) {
        static int blocking = -1;
        if (blocking < 0) {
            const char *v = getenv("CUDA_LAUNCH_BLOCKING");
            blocking = v && v[0] && v[0] != '0';
        }
        if (prof_on() && kernel)
            r = prof_launch(fh, SK ? SK->module : f && f->K ? f->K->module : 0, kernel, grid, block, (unsigned)shared_bytes,
                            (CUhandle)stream, args);
        else
            r = hw.LaunchKernel(fh, grid[0], grid[1], grid[2], block[0], block[1], block[2], (unsigned)shared_bytes, stream, args, 0);
        /* (as NVIDIA's run time: the launch returns when the kernel has run, with its error. Its stream's work only:
           a whole-context synchronisation while a stream is being captured into a graph is an error that ends the
           capture, and a launch inside a capture runs nothing to wait for) */
        if (!r && blocking) {
            int cap = 0;
            if (hw.StreamIsCapturing((CUhandle)stream, &cap) || !cap)
                r = hw.StreamSynchronize((CUhandle)stream);
        }
    }
    if (verbose() && kernel && (r || getenv("MCUDA_TRACE")))
        fprintf(stderr, "mcuda: launch %s: %d\n", kernel, r);
    if (r)
        hw_err_set(r);
    return r;
}

CUdeviceptr hw_symbol(const void *p, size_t *left)
{
    const char *c = (const char *)p;
    CUdeviceptr d = 0;
    int j, err;
    hw_lock();
    take();
    for (j = 0; j < nglobs; j++)
        if (c >= globs[j].host && c < globs[j].host + globs[j].size) {
            err = glob_dev(j);
            if (!err) {
                d = globs[j].dev[hw_cur()] + (CUdeviceptr)(c - globs[j].host);
                if (left)
                    *left = globs[j].size - (size_t)(c - globs[j].host);
            }
            break;
        }
    hw_unlock();
    return d;
}

/* After a copy of n bytes to the block of the device global at p: the same bytes into every loaded kernel's copy of it, if
   it is __constant__ (async: in stream s's order). 0 or the driver's error. */
int hw_symbol_sync(const void *p, size_t n, int async, CUhandle s)
{
    const char *c = (const char *)p;
    int j, k, r = 0, d = hw_cur();
    hw_lock();
    take();
    for (j = 0; j < nglobs; j++)
        if (c >= globs[j].host && c < globs[j].host + globs[j].size) {
            const Glob *G = &globs[j];
            size_t off = (size_t)(c - G->host);
            if (!G->cnst || !G->dev[d])
                break;
            if (n > G->size - off)
                n = G->size - off;
            for (k = 0; !r && k < G->ncc[d]; k++)
                r = async ? hw.MemcpyDtoDAsync(G->cc[d][k] + off, G->dev[d] + off, n, s) : hw.MemcpyDtoD(G->cc[d][k] + off, G->dev[d] + off, n);
            break;
        }
    hw_unlock();
    return r;
}

void *__mcuda_symbol(struct __mcuda_module *m, const char *name)
{
    void *h;
    if (!m || !name)
        return 0;
    h = host_of(m, name, (int)strlen(name));
    return h;
}

CUhandle hw_kernel_of(const void *p)
{
    CUhandle fh = 0;
    int i, err;
    hw_lock();
    take();
    for (i = 0; i < nmods && !fh; i++) {
        const struct __mcuda_sym *y;
        for (y = mods[i].m->syms; y && y->name; y++)
            if (y->addr == p) {
                Fn *f = fn_get(mods[i].m, y->name, &err);
                if (f)
                    fh = f->f;
                break;
            }
    }
    hw_unlock();
    return fh;
}

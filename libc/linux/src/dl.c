/* The loader for x86-64 Linux: shared objects mapped, relocated, initialised and looked up by name. One piece
   of code for three situations:

   - A dynamically linked program. The C library as a shared object (libc.so) is also the program the kernel
     starts for it (PT_INTERP, ld-mcc-x86_64.so.1): _dlstart below relocates the library itself, maps what the
     program needs (DT_NEEDED, breadth first), lays out thread-local storage, relocates everything, runs the
     initialisers in order of dependence and jumps to the program. dlopen and its family then work on the same
     list of objects.
   - A statically linked program, which has no loader and no shared C library: dlopen maps a shared object into
     it all the same.
   - Either kind of program loading an object built for the GNU C library (NVIDIA's libcuda.so.1): what such an
     object imports from "libc.so.6" and its companions (libm, libdl, libpthread, librt) is this library, looked
     up by name in the table of glibcabi.c, which holds the functions under the names and with the calling
     conventions the GNU library gives them. Such an object is "foreign": it needs one of those names, or says
     which versions of symbols it wants. In a static program every loaded object is taken to be one.

   An object of our own kind (it needs "libc.so") finds symbols the way ELF says: the program first, then the
   objects loaded with it in order, then, for one loaded by dlopen, that object and what it needs.
   What there is not: symbol versions (a name has one meaning), lazy binding (everything is bound when loaded),
   dlmopen's name spaces, unloading of a foreign object or of one opened RTLD_GLOBAL.
   MCC_DLDEBUG=1 in the environment reports every request, where an object was found and what it lacked. */
#ifdef __x86_64__
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "thread.h"

typedef uint64_t u64;
typedef uint32_t u32;
typedef uint16_t u16;
typedef unsigned char u8;

typedef struct {
    u8 ident[16];
    u16 type, machine;
    u32 version;
    u64 entry, phoff, shoff;
    u32 flags;
    u16 ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} Ehdr;
typedef struct {
    u32 type, flags;
    u64 offset, vaddr, paddr, filesz, memsz, align;
} Phdr;
typedef struct {
    int64_t tag;
    u64 val;
} Dyn;
typedef struct {
    u32 name;
    u8 info, other;
    u16 shndx;
    u64 value, size;
} Sym;
typedef struct {
    u64 offset, info;
    int64_t addend;
} Rela;

enum { PT_LOAD = 1, PT_DYNAMIC = 2, PT_INTERP = 3, PT_PHDR = 6, PT_TLS = 7, PT_GNU_RELRO = 0x6474e552 };
enum {
    DT_NEEDED = 1, DT_PLTRELSZ = 2, DT_HASH = 4, DT_STRTAB = 5, DT_SYMTAB = 6, DT_RELA = 7, DT_RELASZ = 8,
    DT_INIT = 12, DT_FINI = 13, DT_SONAME = 14, DT_RPATH = 15, DT_SYMBOLIC = 16, DT_DEBUG = 21, DT_JMPREL = 23,
    DT_INIT_ARRAY = 25, DT_FINI_ARRAY = 26, DT_INIT_ARRAYSZ = 27, DT_FINI_ARRAYSZ = 28, DT_RUNPATH = 29, DT_FLAGS = 30,
    DT_PREINIT_ARRAY = 32, DT_PREINIT_ARRAYSZ = 33, DT_GNU_HASH = 0x6ffffef5, DT_VERNEED = 0x6ffffffe
};
enum { R_64 = 1, R_COPY = 5, R_GLOB_DAT = 6, R_JUMP_SLOT = 7, R_RELATIVE = 8, R_DTPMOD64 = 16, R_DTPOFF64 = 17, R_TPOFF64 = 18, R_IRELATIVE = 37 };

typedef struct Lib Lib;
struct Lib {
    /* what a debugger reads of it (struct link_map), and the list of all objects in the order they were loaded */
    u64 l_addr;
    char *l_name;
    Dyn *l_ld;
    Lib *l_next, *l_prev;

    char *path, *soname;
    u8 *base;      /* what a virtual address of the object is added to */
    u8 *lo;
    size_t span;
    Phdr *phdr;
    int phnum;
    Dyn *dyn;
    Sym *symtab;
    const char *strtab;
    u32 *hash;     /* DT_HASH, or 0 */
    u32 *gnu;      /* DT_GNU_HASH, or 0 */
    Rela *rela, *jmprel;
    size_t nrela, njmprel;
    u64 init, fini, entry;
    u64 *init_array, *fini_array, *preinit_array;
    size_t ninit, nfini, npreinit;
    const char *runpath;
    Lib **needs;
    int nneeds;
    Lib **scope;   /* it and everything it needs, breadth first (made when dlopen or dlsym asks) */
    int nscope;
    Lib *root;     /* the object dlopen loaded it for; 0: it was there when the program started */
    size_t tls_mod; /* its module number in the table of thread-local images (thread.h), or 0 */
    u64 tls_vaddr, tls_filesz, tls_memsz, tls_align;
    u64 relro, relro_size;
    int refs;      /* how often dlopen was asked for it */
    u8 libc;       /* the handle that stands for this program's C library under the GNU library's names */
    u8 foreign;    /* built for the GNU C library: its imports go through the table of glibcabi.c */
    u8 global;     /* everybody's lookups see it: loaded with the program, or RTLD_GLOBAL */
    u8 nodelete, ready, inited, symbolic, needs_done, mark, mapped, is_app;
};

struct Found {
    void *addr;
    Lib *lib; /* 0: from the table of glibcabi.c */
    Sym *sym;
};

void *__glibc_lookup(const char *name); /* glibcabi.c */
extern char **environ;

static Lib *libs, *libs_tail;
static Lib self_lib;
static Lib *app, *ldso;  /* a dynamically linked program: the executable, and this library */
#ifdef __MCC_LIBC_SO__
static int ldso_listed;
#endif
static int dl_dynamic;   /* the loader started this program */
static pthread_mutex_t dl_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
static char dl_msg[512];
static int dl_failed;
static Lib **inited;     /* in the order their initialisers ran */
static int ninited;
static int dl_argc;
static char **dl_argv;
static unsigned long long dl_adds, dl_subs;

struct r_debug _r_debug;
void _dl_debug_state(void) {} /* a debugger puts a breakpoint here: the list of objects has changed */

static int dl_debug(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("MCC_DLDEBUG");
        v = e && e[0] && e[0] != '0';
    }
    return v;
}

static void dl_err(const char *what, const char *arg)
{
    snprintf(dl_msg, sizeof dl_msg, "%s%s%s", what, arg ? ": " : "", arg ? arg : "");
    dl_failed = 1;
    if (dl_debug())
        fprintf(stderr, "dl: %s\n", dl_msg);
}

static const char *base_name(const char *p)
{
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

/* the names under which the GNU C library is asked for: all of them are this program's C library */
static int is_libc(const char *name)
{
    static const char *const names[] = {"libc.so.6", "libm.so.6", "libdl.so.2", "libpthread.so.0", "librt.so.1",
                                        "ld-linux-x86-64.so.2", "libutil.so.1", 0};
    int i;
    name = base_name(name);
    for (i = 0; names[i]; i++)
        if (!strcmp(name, names[i]))
            return 1;
    /* (in a static program so is our own shared C library, which an object of our own kind needs: the program has
       the library in it, and a second one beside it would not do) */
    if (!dl_dynamic && (!strcmp(name, "libc.so") || !strcmp(name, "ld-mcc-x86_64.so.1")))
        return 1;
    return 0;
}

static u32 sysv_hash(const char *s)
{
    u32 h = 0, g;
    for (; *s; s++) {
        h = (h << 4) + (u8)*s;
        g = h & 0xf0000000;
        if (g)
            h ^= g >> 24;
        h &= ~g;
    }
    return h;
}

static u32 gnu_hash(const char *s)
{
    u32 h = 5381;
    for (; *s; s++)
        h = h * 33 + (u8)*s;
    return h;
}

/* Does the entry define the name for others? With plt: also an undefined function that has a value, which is
   the executable's own entry for a function of a shared object, and stands for the function's address. */
static int sym_ok(const Sym *s, int plt)
{
    int bind = s->info >> 4;
    if (bind != 1 && bind != 2 && bind != 10)
        return 0;
    return s->shndx || (plt && s->value && (s->info & 15) == 2);
}

/* a symbol the object defines (global or weak), by name */
static Sym *lib_sym(Lib *l, const char *name, int plt)
{
    Sym *s;
    if (!l->symtab)
        return 0;
    if (l->gnu) {
        u32 nb = l->gnu[0], symoff = l->gnu[1], bloom = l->gnu[2];
        u32 *buckets = l->gnu + 4 + bloom * 2, *chain = buckets + nb;
        u32 h = gnu_hash(name), i;
        if (!nb)
            return 0;
        i = buckets[h % nb];
        if (i < symoff)
            return 0;
        for (;; i++) {
            u32 c = chain[i - symoff];
            s = &l->symtab[i];
            if ((c | 1) == (h | 1) && sym_ok(s, plt) && !strcmp(l->strtab + s->name, name))
                return s;
            if (c & 1)
                return 0;
        }
    }
    if (l->hash) {
        u32 nb = l->hash[0], *buckets = l->hash + 2, *chain = buckets + nb, i;
        if (!nb)
            return 0;
        for (i = buckets[sysv_hash(name) % nb]; i; i = chain[i]) {
            s = &l->symtab[i];
            if (sym_ok(s, plt) && !strcmp(l->strtab + s->name, name))
                return s;
        }
    }
    return 0;
}

/* how many entries the object's symbol table has */
static u32 lib_nsyms(Lib *l)
{
    if (l->hash)
        return l->hash[1];
    if (l->gnu) {
        u32 nb = l->gnu[0], symoff = l->gnu[1], bloom = l->gnu[2];
        u32 *buckets = l->gnu + 4 + bloom * 2, *chain = buckets + nb, i, top = 0;
        for (i = 0; i < nb; i++)
            if (buckets[i] > top)
                top = buckets[i];
        if (top < symoff)
            return symoff;
        while (!(chain[top - symoff] & 1))
            top++;
        return top + 1;
    }
    return 0;
}

static void *sym_addr(Lib *l, Sym *s)
{
    void *p = l->base + s->value;
    if ((s->info & 15) == 10) /* STT_GNU_IFUNC: the address is what its resolver returns */
        p = ((void *(*)(void))p)();
    return p;
}

static void found(struct Found *r, Lib *l, Sym *s)
{
    r->lib = l;
    r->sym = s;
    r->addr = (s->info & 15) == 6 ? 0 : sym_addr(l, s);
}

/* NAME as a foreign object L refers to it: this program's C library first (the table), then L, then what L
   needs, then every other foreign object */
static int foreign_find(Lib *l, const char *name, int depth, struct Found *r)
{
    void *p = __glibc_lookup(name);
    Sym *s;
    Lib *o;
    int i;
    if (p) {
        r->addr = p;
        r->lib = 0;
        r->sym = 0;
        return 1;
    }
    if (l && !l->libc) {
        s = lib_sym(l, name, 0);
        if (s) {
            found(r, l, s);
            return 1;
        }
        for (i = 0; i < l->nneeds && depth < 8; i++)
            if (!l->needs[i]->libc && foreign_find(l->needs[i], name, depth + 1, r))
                return 1;
    }
    if (depth == 0)
        for (o = libs; o; o = o->l_next)
            if (o != l && o->foreign && (s = lib_sym(o, name, 0)) != 0) {
                found(r, o, s);
                return 1;
            }
    return 0;
}

/* NAME as an object of our own kind refers to it: the objects everybody sees, in the order they were loaded (the
   program first); then, for an object that dlopen brought, the object it came with and what that needs. skip:
   not in FROM itself (the program asking for the original of data it holds a copy of). plt: the program's
   own entry for a function counts as the function. */
static int native_find(Lib *from, const char *name, int plt, int skip, struct Found *r)
{
    Lib *l;
    Sym *s;
    int i;
    if (from && from->symbolic && !skip && (s = lib_sym(from, name, 0)) != 0) {
        found(r, from, s);
        return 1;
    }
    for (l = libs; l; l = l->l_next) {
        if (!l->global || (skip && l == from))
            continue;
        if ((s = lib_sym(l, name, plt && l->is_app)) != 0) {
            found(r, l, s);
            return 1;
        }
    }
    if (from && from->root)
        for (i = 0; i < from->root->nscope; i++) {
            l = from->root->scope[i];
            if (l->global || l->libc || (skip && l == from))
                continue;
            if ((s = lib_sym(l, name, 0)) != 0) {
                found(r, l, s);
                return 1;
            }
        }
    return 0;
}

static int find(Lib *l, const char *name, int plt, int skip, struct Found *r)
{
    return l->foreign ? foreign_find(l, name, 0, r) : native_find(l, name, plt, skip, r);
}

/* Relocates. boot: the library relocating itself before anything else is known: a name means its own
   definition, or is left for later; its thread-local objects lie boot_tls below the thread pointer. */
static size_t boot_tls;

static int relocate(Lib *l, Rela *r, size_t n, int boot)
{
    size_t i;
    int bad = 0;
    for (i = 0; i < n; i++, r++) {
        u32 type = (u32)r->info, si = (u32)(r->info >> 32);
        u64 *where = (u64 *)(l->base + r->offset);
        Sym *s = &l->symtab[si];
        const char *name = l->strtab + s->name;
        struct Found f;
        int have = 0;
        if (type == R_RELATIVE) {
            *where = (u64)(l->base + r->addend);
            continue;
        }
        if (type == R_IRELATIVE) {
            *where = (u64)((void *(*)(void))(l->base + r->addend))();
            continue;
        }
        if (!type)
            continue;
        if (type != R_64 && type != R_GLOB_DAT && type != R_JUMP_SLOT && type != R_COPY && type != R_DTPMOD64 &&
            type != R_DTPOFF64 && type != R_TPOFF64) {
            char num[32];
            sprintf(num, "%u", type);
            dl_err("relocation of a kind this loader has not", num);
            return -1;
        }
        /* the symbol */
        if (si) {
            if (boot) {
                Sym *d = lib_sym(l, name, 0);
                if (!d)
                    continue;
                found(&f, l, d);
                have = 1;
            } else if ((s->info >> 4) == 0 || ((s->other & 3) >= 2 && s->shndx)) {
                found(&f, l, s); /* a local, hidden or protected one: the object's own */
                have = 1;
            } else
                have = find(l, name, type != R_JUMP_SLOT, type == R_COPY, &f);
            if (!have && (s->info >> 4) != 2) { /* (a weak one that nothing defines is 0) */
                if (!bad) { /* (the first is the message; the trace has them all) */
                    char buf[400];
                    snprintf(buf, sizeof buf, "%s (%s wants it)", name, l->path);
                    dl_err("undefined symbol", buf);
                } else if (dl_debug())
                    fprintf(stderr, "dl: undefined symbol: %s\n", name);
                bad++;
                continue;
            }
        }
        switch (type) {
        case R_64:
            *where = have ? (u64)f.addr + (u64)r->addend : 0;
            break;
        case R_GLOB_DAT: case R_JUMP_SLOT:
            *where = have ? (u64)f.addr : 0;
            break;
        case R_COPY:
            if (have && f.sym)
                memcpy(where, f.addr, f.sym->size < s->size ? f.sym->size : s->size);
            break;
        case R_DTPMOD64:
            if (boot)
                break;
            if (si && have && !f.lib) {
                dl_err("a thread-local object that is not one in this C library", name);
                return -1;
            }
            *where = si ? (have ? f.lib->tls_mod : 0) : l->tls_mod;
            break;
        case R_DTPOFF64:
            *where = (si && have && f.sym ? f.sym->value : 0) + (u64)r->addend;
            break;
        case R_TPOFF64: {
            Lib *d = si ? (have ? f.lib : 0) : l;
            size_t off;
            if (si && !have) {
                *where = 0;
                break;
            }
            if (!d) {
                dl_err("a thread-local object that is not one in this C library", name);
                return -1;
            }
            off = boot ? boot_tls : d->tls_mod ? __tls_mods[d->tls_mod].off : 0;
            if (!off) {
                dl_err("the object wants its thread-local storage at a fixed place and there is no room left for that", l->path);
                return -1;
            }
            *where = (si && f.sym ? f.sym->value : 0) + (u64)r->addend - off;
            break;
        }
        }
    }
    return bad ? -1 : 0;
}

/* NAME in the directory DIR (DN characters of it). With VER, NAME is "libx.so.1" and any "libx.so.*" there
   will do, the last in order of name: a container run time mounts a driver's library under its full version
   (libcuda.so.615.71.10) and leaves the short name to a link that ldconfig makes, which may not have run. */
static int try_path(const char *dir, size_t dn, const char *name, int ver, char *out, size_t cap)
{
    DIR *d;
    struct dirent *de;
    const char *so;
    size_t pn;
    int found = 0;
    if (dn + strlen(name) + 2 > cap)
        return 0;
    memcpy(out, dir, dn);
    out[dn] = '/';
    if (!ver) {
        strcpy(out + dn + 1, name);
        return access(out, R_OK) == 0;
    }
    so = strstr(name, ".so.");
    if (!so)
        return 0;
    pn = (size_t)(so - name) + 4;
    out[dn] = 0;
    d = opendir(out);
    if (!d)
        return 0;
    out[dn] = '/';
    out[dn + 1] = 0;
    while ((de = readdir(d)) != 0) {
        if (strncmp(de->d_name, name, pn) != 0 || dn + strlen(de->d_name) + 2 > cap)
            continue;
        if (found && strcmp(de->d_name, out + dn + 1) <= 0)
            continue;
        strcpy(out + dn + 1, de->d_name);
        found = 1;
    }
    closedir(d);
    return found && access(out, R_OK) == 0;
}

/* a list of directories separated by colons; in an object's own list $ORIGIN is the directory the object is in */
static int try_list(const char *list, const char *origin, const char *name, int ver, char *out, size_t cap)
{
    const char *p, *e;
    char dir[1024];
    for (p = list; p && *p; p = *e ? e + 1 : e) {
        size_t n;
        e = p + strcspn(p, ":");
        n = (size_t)(e - p);
        if (!n || n >= sizeof dir)
            continue;
        if (origin && (!strncmp(p, "$ORIGIN", 7) || !strncmp(p, "${ORIGIN}", 9))) {
            size_t skip = p[1] == '{' ? 9 : 7;
            const char *slash = strrchr(origin, '/');
            size_t on = slash ? (size_t)(slash - origin) : 1;
            if (on + n - skip >= sizeof dir)
                continue;
            memcpy(dir, slash ? origin : ".", on);
            memcpy(dir + on, p + skip, n - skip);
            n = on + n - skip;
        } else
            memcpy(dir, p, n);
        if (try_path(dir, n, name, ver, out, cap))
            return 1;
    }
    return 0;
}

static const char *library_path; /* the loader run as a command: --library-path */

/* where NAME is: as given when it has a slash; else the list of the object that asks (DT_RUNPATH),
   LD_LIBRARY_PATH (not in a program that runs with rights its user has not), the directory this library is in,
   then the directories where distributions and NVIDIA's container run time put libraries (there is no
   ld.so.cache to ask); first under its own name everywhere, then under a longer version of it */
static int find_lib(const char *name, Lib *by, char *out, size_t cap)
{
    static const char *const dirs[] = {"/usr/lib/x86_64-linux-gnu", "/usr/lib64", "/lib/x86_64-linux-gnu", "/lib64",
                                       "/usr/lib", "/lib", "/usr/local/lib", "/usr/local/nvidia/lib64",
                                       "/usr/local/nvidia/lib", 0};
    int i, ver;
    if (strchr(name, '/')) {
        if (strlen(name) + 1 > cap || access(name, R_OK) != 0)
            return 0;
        strcpy(out, name);
        return 1;
    }
    for (ver = 0; ver < 2; ver++) {
        if (by && by->runpath && try_list(by->runpath, by->path, name, ver, out, cap))
            return 1;
        if (library_path && try_list(library_path, 0, name, ver, out, cap))
            return 1;
        if (!__libc_secure && try_list(getenv("LD_LIBRARY_PATH"), 0, name, ver, out, cap))
            return 1;
        if (ldso && ldso->path && strchr(ldso->path, '/') &&
            try_path(ldso->path, (size_t)(strrchr(ldso->path, '/') - ldso->path), name, ver, out, cap))
            return 1;
        for (i = 0; dirs[i]; i++)
            if (try_path(dirs[i], strlen(dirs[i]), name, ver, out, cap))
                return 1;
    }
    return 0;
}

static Lib *find_loaded(const char *name)
{
    Lib *l;
    const char *b = base_name(name);
    for (l = libs; l; l = l->l_next)
        if (!strcmp(l->path, name) || (!l->is_app && !strcmp(base_name(l->path), b)) || (l->soname && !strcmp(l->soname, b)))
            return l;
    return 0;
}

static void list_add(Lib *l)
{
    l->l_prev = libs_tail;
    l->l_next = 0;
    if (libs_tail)
        libs_tail->l_next = l;
    else
        libs = l;
    libs_tail = l;
    dl_adds++;
}

static void list_remove(Lib *l)
{
    if (l->l_prev)
        l->l_prev->l_next = l->l_next;
    else
        libs = l->l_next;
    if (l->l_next)
        l->l_next->l_prev = l->l_prev;
    else
        libs_tail = l->l_prev;
    dl_subs++;
}

/* What the object's headers and dynamic section say, once it is in memory (base, phdr, phnum are set). */
static int decode(Lib *l)
{
    Dyn *d;
    u64 lo = ~(u64)0, hi = 0, rpath = 0, runpath = 0, soname = 0;
    size_t relasz = 0, pltsz = 0;
    int i;
    for (i = 0; i < l->phnum; i++) {
        Phdr *p = &l->phdr[i];
        if (p->type == PT_DYNAMIC)
            l->dyn = (Dyn *)(l->base + p->vaddr);
        else if (p->type == PT_TLS && p->memsz) {
            l->tls_vaddr = p->vaddr;
            l->tls_filesz = p->filesz;
            l->tls_memsz = p->memsz;
            l->tls_align = p->align ? p->align : 1;
        } else if (p->type == PT_GNU_RELRO) {
            l->relro = p->vaddr;
            l->relro_size = p->memsz;
        } else if (p->type == PT_LOAD) {
            if (p->vaddr < lo)
                lo = p->vaddr;
            if (p->vaddr + p->memsz > hi)
                hi = p->vaddr + p->memsz;
        }
    }
    if (!l->lo && hi > lo) {
        l->lo = l->base + (lo & ~(u64)4095);
        l->span = ((hi + 4095) & ~(u64)4095) - (lo & ~(u64)4095);
    }
    l->l_addr = (u64)l->base;
    l->l_ld = l->dyn;
    if (!l->dyn)
        return 0;
    for (d = l->dyn; d->tag; d++) {
        u8 *p = l->base + d->val;
        switch ((u64)d->tag) {
        case DT_STRTAB: l->strtab = (const char *)p; break;
        case DT_SYMTAB: l->symtab = (Sym *)p; break;
        case DT_HASH: l->hash = (u32 *)p; break;
        case DT_GNU_HASH: l->gnu = (u32 *)p; break;
        case DT_RELA: l->rela = (Rela *)p; break;
        case DT_RELASZ: relasz = d->val; break;
        case DT_JMPREL: l->jmprel = (Rela *)p; break;
        case DT_PLTRELSZ: pltsz = d->val; break;
        case DT_INIT: l->init = d->val; break;
        case DT_FINI: l->fini = d->val; break;
        case DT_INIT_ARRAY: l->init_array = (u64 *)p; break;
        case DT_INIT_ARRAYSZ: l->ninit = d->val / 8; break;
        case DT_FINI_ARRAY: l->fini_array = (u64 *)p; break;
        case DT_FINI_ARRAYSZ: l->nfini = d->val / 8; break;
        case DT_PREINIT_ARRAY: l->preinit_array = (u64 *)p; break;
        case DT_PREINIT_ARRAYSZ: l->npreinit = d->val / 8; break;
        case DT_SONAME: soname = d->val + 1; break;
        case DT_RPATH: rpath = d->val + 1; break;
        case DT_RUNPATH: runpath = d->val + 1; break;
        case DT_SYMBOLIC: l->symbolic = 1; break;
        case DT_FLAGS: if (d->val & 2) l->symbolic = 1; break;
        case DT_VERNEED: l->foreign = 1; break;
        }
    }
    l->nrela = relasz / sizeof(Rela);
    l->njmprel = pltsz / sizeof(Rela);
    if (!l->strtab)
        return 0;
    if (soname)
        l->soname = (char *)l->strtab + soname - 1;
    if (runpath || rpath)
        l->runpath = l->strtab + (runpath ? runpath : rpath) - 1;
    for (d = l->dyn; d->tag; d++)
        if (d->tag == DT_NEEDED && is_libc(l->strtab + d->val))
            l->foreign = 1;
    if (!dl_dynamic)
        l->foreign = 1;
    return 1;
}

static void unmap(Lib *l)
{
    if (l->mapped && l->lo)
        munmap(l->lo, l->span);
    free(l->needs);
    free(l->scope);
    if (l->mapped)
        free(l->path);
    free(l);
}

/* Maps the file: a shared object anywhere, a program linked for fixed addresses (exe) at those. */
static Lib *map(const char *path, int exe)
{
    Ehdr eh;
    Phdr *ph = 0;
    Lib *l = 0;
    u64 lo = ~(u64)0, hi = 0;
    u8 *m = (u8 *)MAP_FAILED;
    int fd, i, fixed;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        dl_err("cannot open", path);
        return 0;
    }
    if (pread(fd, &eh, sizeof eh, 0) != (ssize_t)sizeof eh || memcmp(eh.ident, "\177ELF\2\1", 6) != 0 ||
        (eh.type != 3 && !(exe && eh.type == 2)) || eh.machine != 62 || eh.phentsize != sizeof(Phdr)) {
        dl_err(exe ? "not a program for x86-64" : "not a shared object for x86-64", path);
        goto fail;
    }
    fixed = eh.type == 2;
    ph = (Phdr *)malloc(eh.phnum * sizeof(Phdr));
    if (!ph || pread(fd, ph, eh.phnum * sizeof(Phdr), (off_t)eh.phoff) != (ssize_t)(eh.phnum * sizeof(Phdr))) {
        dl_err("cannot read", path);
        goto fail;
    }
    for (i = 0; i < eh.phnum; i++) {
        if (ph[i].type != PT_LOAD)
            continue;
        if (ph[i].vaddr < lo)
            lo = ph[i].vaddr;
        if (ph[i].vaddr + ph[i].memsz > hi)
            hi = ph[i].vaddr + ph[i].memsz;
    }
    if (hi <= lo) {
        dl_err("nothing to load in", path);
        goto fail;
    }
    lo &= ~(u64)4095;
    hi = (hi + 4095) & ~(u64)4095;
    m = (u8 *)mmap(fixed ? (void *)lo : 0, hi - lo, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | (fixed ? 0x100000 /* MAP_FIXED_NOREPLACE */ : 0), -1, 0);
    if (m == (u8 *)MAP_FAILED || (fixed && m != (u8 *)lo)) {
        dl_err("no address space for", path);
        goto fail;
    }
    l = (Lib *)calloc(1, sizeof *l);
    if (!l)
        goto fail;
    l->lo = m;
    l->span = hi - lo;
    l->base = m - lo;
    l->path = strdup(path);
    l->l_name = l->path;
    l->mapped = 1;
    for (i = 0; i < eh.phnum; i++) {
        u64 start, end, fend, off;
        int prot;
        if (ph[i].type != PT_LOAD)
            continue;
        prot = (ph[i].flags & 4 ? PROT_READ : 0) | (ph[i].flags & 2 ? PROT_WRITE : 0) | (ph[i].flags & 1 ? PROT_EXEC : 0);
        start = ph[i].vaddr & ~(u64)4095;
        off = ph[i].offset - (ph[i].vaddr - start);
        fend = ph[i].vaddr + ph[i].filesz;                  /* where what the file holds ends */
        end = (ph[i].vaddr + ph[i].memsz + 4095) & ~(u64)4095;
        if (ph[i].filesz) {
            u64 fpages = (fend + 4095) & ~(u64)4095;
            if (mmap(l->base + start, fpages - start, prot, MAP_PRIVATE | MAP_FIXED, fd, (off_t)off) == MAP_FAILED) {
                dl_err("cannot map", path);
                goto fail;
            }
            if (ph[i].memsz > ph[i].filesz && (prot & PROT_WRITE))
                memset(l->base + fend, 0, fpages - fend); /* the rest of the last page is not the file's */
            if (end > fpages && mmap(l->base + fpages, end - fpages, prot, MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS, -1, 0) == MAP_FAILED) {
                dl_err("cannot map", path);
                goto fail;
            }
        } else if (mmap(l->base + start, end - start, prot, MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS, -1, 0) == MAP_FAILED) {
            dl_err("cannot map", path);
            goto fail;
        }
    }
    close(fd);
    fd = -1;
    /* the program headers as the object has them in memory, if it has (dl_iterate_phdr); else our copy */
    l->phdr = ph;
    l->phnum = eh.phnum;
    for (i = 0; i < eh.phnum; i++)
        if (ph[i].type == PT_LOAD && ph[i].offset <= eh.phoff && eh.phoff + eh.phnum * sizeof(Phdr) <= ph[i].offset + ph[i].filesz) {
            l->phdr = (Phdr *)(l->base + ph[i].vaddr + (eh.phoff - ph[i].offset));
            free(ph);
            break;
        }
    ph = 0;
    if (!decode(l) || (!exe && (!l->symtab || (!l->hash && !l->gnu)))) {
        dl_err(l->dyn ? "no symbol table in" : "no dynamic section in", path);
        goto fail;
    }
    l->entry = eh.entry;
    if (dl_debug())
        fprintf(stderr, "dl: %s at %p, %lu bytes%s\n", path, (void *)l->lo, (unsigned long)l->span, l->foreign ? " (built for the GNU C library)" : "");
    return l;
fail:
    if (fd >= 0)
        close(fd);
    free(ph);
    if (l)
        unmap(l);
    else if (m != (u8 *)MAP_FAILED)
        munmap(m, hi - lo);
    return 0;
}

/* NAME as BY needs it (or dlopen asks for it): the object, loaded now if it was not */
static Lib *open_lib(const char *name, Lib *by)
{
    char path[1024];
    Lib *l;
    if (is_libc(name)) {
        self_lib.libc = 1;
        self_lib.ready = 1;
        self_lib.path = (char *)"";
        return &self_lib;
    }
    l = find_loaded(name);
    if (l)
        return l;
#ifdef __MCC_LIBC_SO__
    if (ldso && !ldso_listed && !strcmp(base_name(name), ldso->soname ? ldso->soname : "libc.so")) {
        ldso_listed = 1; /* this library itself, in the list where it is first needed */
        list_add(ldso);
        return ldso;
    }
#endif
    if (!find_lib(name, by, path, sizeof path)) {
        dl_err("no such shared object", name);
        return 0;
    }
    l = find_loaded(path);
    if (l)
        return l;
    l = map(path, 0);
    if (!l)
        return 0;
    if (by && by->foreign)
        l->foreign = 1; /* what an object built for the GNU C library brings is of its kind */
    list_add(l);
    return l;
}

/* Loads what FIRST and every object after it in the list need, and what those need: breadth first. */
static int load_needs(Lib *first)
{
    Lib *l;
    Dyn *d;
    for (l = first; l; l = l->l_next) {
        int n = 0;
        if (l->needs_done || !l->dyn)
            continue;
        l->needs_done = 1;
        for (d = l->dyn; d->tag; d++)
            n += d->tag == DT_NEEDED;
        l->needs = (Lib **)calloc((size_t)n + 1, sizeof(Lib *));
        if (!l->needs)
            return -1;
        for (d = l->dyn; d->tag; d++)
            if (d->tag == DT_NEEDED) {
                Lib *o = open_lib(l->strtab + d->val, l);
                if (!o) {
                    if (dl_failed && !strstr(dl_msg, "needed by")) {
                        size_t n2 = strlen(dl_msg);
                        snprintf(dl_msg + n2, sizeof dl_msg - n2, " (needed by %s)", l->path);
                    }
                    return -1;
                }
                l->needs[l->nneeds++] = o;
            }
    }
    return 0;
}

/* L and everything it needs, breadth first: where dlsym on its handle looks, and where the objects that came
   with it look after the objects everybody sees. */
static int make_scope(Lib *l)
{
    Lib **q;
    Lib *o;
    int n = 0, cap = 0, i, k, j;
    if (l->scope)
        return 0;
    for (o = libs; o; o = o->l_next)
        cap++;
    q = (Lib **)calloc((size_t)cap + 2, sizeof(Lib *));
    if (!q)
        return -1;
    q[n++] = l;
    for (i = 0; i < n; i++)
        for (k = 0; k < q[i]->nneeds; k++) {
            o = q[i]->needs[k];
            for (j = 0; j < n && q[j] != o; j++)
                ;
            if (j == n && n < cap + 1)
                q[n++] = o;
        }
    l->scope = q;
    l->nscope = n;
    return 0;
}

static void protect(Lib *l)
{
    if (l->relro_size) {
        u64 lo = l->relro & ~(u64)4095, hi = (l->relro + l->relro_size) & ~(u64)4095;
        if (hi > lo)
            mprotect(l->base + lo, hi - lo, PROT_READ);
    }
}

/* The object's initialisers, after those of everything it needs, as ld.so calls them. */
static void run_init(Lib *l)
{
    int i;
    size_t k;
    if (l->inited || l->libc)
        return;
    l->inited = 1;
    for (i = 0; i < l->nneeds; i++)
        run_init(l->needs[i]);
    if (dl_debug() && (l->init || l->ninit))
        fprintf(stderr, "dl: initialisers of %s\n", l->path);
    if (l->init)
        ((void (*)(int, char **, char **))(l->base + l->init))(dl_argc, dl_argv, environ);
    for (k = 0; k < l->ninit; k++)
        if (l->init_array[k] && l->init_array[k] != ~(u64)0)
            ((void (*)(int, char **, char **))l->init_array[k])(dl_argc, dl_argv, environ);
    if (!(ninited & (ninited + 1))) {
        Lib **n = (Lib **)realloc(inited, (size_t)(2 * ninited + 2) * sizeof(Lib *));
        if (!n)
            return;
        inited = n;
    }
    inited[ninited++] = l;
}

/* The destructors of one object; those of an object built for the GNU C library are not run (it is never
   unloaded, and at exit the process goes as a whole). */
static void run_fini(Lib *l)
{
    size_t k;
    if (!l->inited || l->foreign)
        return;
    l->inited = 0;
    for (k = l->nfini; k > 0; k--)
        if (l->fini_array[k - 1] && l->fini_array[k - 1] != ~(u64)0)
            ((void (*)(void))l->fini_array[k - 1])();
    if (l->fini)
        ((void (*)(void))(l->base + l->fini))();
}

static void fini_all(void)
{
    int i;
    for (i = ninited; i > 0; i--)
        run_fini(inited[i - 1]);
}

/* Gives the object's thread-local image a module number. fixed: a place in every thread at a known distance
   from the thread pointer, which an object loaded with the program has, and one loaded later wants when its code
   reads the distance from a slot (R_TPOFF64); the thread that loads it gets the image at once. */
static int tls_register(Lib *l, int fixed)
{
    if (!l->tls_memsz || l->tls_mod)
        return 0;
    l->tls_mod = __tls_add((const char *)l->base + l->tls_vaddr, l->tls_filesz, l->tls_memsz, l->tls_align, fixed);
    if (!l->tls_mod) {
        dl_err("no room for the thread-local storage of", l->path);
        return -1;
    }
    if (fixed && dl_debug())
        fprintf(stderr, "dl: %s: thread-local storage %lu below the thread pointer\n", l->path, (unsigned long)__tls_mods[l->tls_mod].off);
    return 0;
}

static int wants_static_tls(Lib *l)
{
    Dyn *d;
    size_t i;
    for (d = l->dyn; d->tag; d++)
        if (d->tag == DT_FLAGS && (d->val & 0x10))
            return 1;
    for (i = 0; i < l->nrela; i++)
        if ((u32)l->rela[i].info == R_TPOFF64)
            return 1;
    return 0;
}

void __tls_static_init(size_t mod); /* pthread.c: every thread's copy of a module that got its place after they started */

/* What dlopen does with the objects from FIRST to the end of the list, which have just been mapped. */
static int link_new(Lib *first, Lib *root)
{
    Lib *l;
    for (l = first; l; l = l->l_next) {
        l->root = root;
        if (l->tls_memsz) {
            int fixed = wants_static_tls(l);
            if (tls_register(l, fixed))
                return -1;
            if (fixed)
                __tls_static_init(l->tls_mod);
        }
    }
    /* the last first: what an object needs is relocated before it */
    for (l = libs_tail; l; l = l == first ? 0 : l->l_prev) {
        if (relocate(l, l->rela, l->nrela, 0) || relocate(l, l->jmprel, l->njmprel, 0))
            return -1;
        l->ready = 1;
    }
    for (l = first; l; l = l->l_next)
        protect(l);
    return 0;
}

static void debug_list(int state)
{
    _r_debug.r_version = 1;
    _r_debug.r_map = (struct link_map *)libs;
    _r_debug.r_brk = (u64)_dl_debug_state;
    _r_debug.r_state = state;
    _dl_debug_state();
}

#ifdef __mcc_windows__
/* Windows' own DLLs (windows/windll.c), "libcuda.so.1" and its like among them; everything else is ELF here too */
void *__win_dlopen(const char *path); /* 0: no DLL is meant, or it is not there */
int __win_dlhandle(void *handle);
void *__win_dlsym(void *handle, const char *name);
int __win_dlclose(void *handle);
#endif

void *dlopen(const char *path, int flags)
{
    Lib *l, *first, *old_tail, *o;
    int i;
#ifdef __mcc_windows__
    void *w = __win_dlopen(path);
    if (w)
        return w;
#endif
    pthread_mutex_lock(&dl_lock);
    if (dl_debug())
        fprintf(stderr, "dl: dlopen %s\n", path ? path : "(this program)");
    if (!path) {
        l = dl_dynamic ? app : open_lib("libc.so.6", 0);
        goto out;
    }
    if (flags & RTLD_NOLOAD) {
        l = is_libc(path) ? open_lib(path, 0) : find_loaded(path);
        if (!l)
            goto out;
    } else {
        old_tail = libs_tail;
        l = open_lib(path, 0);
        if (!l)
            goto out;
        first = old_tail ? old_tail->l_next : libs;
        if (first) {
            /* new objects: what they need, their places in the list a debugger sees, relocation, initialisers */
            debug_list(RT_ADD);
            if (load_needs(first) || make_scope(l) || link_new(first, l)) {
                while (libs_tail != old_tail) {
                    o = libs_tail;
                    list_remove(o);
                    if (o->tls_mod)
                        __tls_mods[o->tls_mod].dead = 1;
                    unmap(o);
                }
                debug_list(RT_CONSISTENT);
                l = 0;
                goto out;
            }
            debug_list(RT_CONSISTENT);
            run_init(l);
            for (o = first; o; o = o->l_next)
                run_init(o);
        }
    }
    if (!l->libc && !l->is_app) {
        l->refs++;
        if (flags & RTLD_NODELETE)
            l->nodelete = 1;
        if ((flags & RTLD_GLOBAL) && !make_scope(l))
            for (i = 0; i < l->nscope; i++)
                l->scope[i]->global = 1;
    }
out:
    pthread_mutex_unlock(&dl_lock);
    return l;
}

static void *found_addr(struct Found *f)
{
    if (f->sym && (f->sym->info & 15) == 6) { /* a thread-local object: this thread's */
        size_t ti[2];
        ti[0] = f->lib->tls_mod;
        ti[1] = f->sym->value;
        return __tls_get_addr(ti);
    }
    return f->addr;
}

/* dlsym for the caller that returns to ra */
static void *sym_for(void *handle, const char *name, u8 *ra)
{
    Lib *l = (Lib *)handle, *o;
    struct Found f;
    Sym *s;
    void *p = 0;
    int i, have = 0, native;
#ifdef __mcc_windows__
    if (__win_dlhandle(handle)) {
        if (!(p = __win_dlsym(handle, name)))
            dl_err("undefined symbol", name);
        return p;
    }
#endif
    pthread_mutex_lock(&dl_lock);
    /* who asks: an object built for the GNU C library means that library's names when it asks for "the program's" or
       "the next" (NVIDIA's driver finds eventfd so), whatever kind the program is */
    for (o = libs; o; o = o->l_next)
        if (ra >= o->lo && ra < o->lo + o->span)
            break;
    native = dl_dynamic && !(o && o->foreign);
    if (handle == RTLD_NEXT) {
        /* the objects after the one that asks */
        for (o = o ? o->l_next : libs; o && !have; o = o->l_next)
            if (o->global && (s = lib_sym(o, name, 0)) != 0) {
                found(&f, o, s);
                have = 1;
            }
        if (!have && !native)
            have = foreign_find(0, name, 0, &f);
    } else if (handle == RTLD_DEFAULT || l->is_app) {
        have = native ? native_find(0, name, 0, 0, &f) : foreign_find(0, name, 0, &f);
    } else if (l->libc) {
        have = foreign_find(0, name, 0, &f);
    } else if (l->foreign) {
        s = lib_sym(l, name, 0);
        if (s) {
            found(&f, l, s);
            have = 1;
        }
        for (i = 0; !have && i < l->nneeds; i++) {
            if (l->needs[i]->libc) {
                f.addr = __glibc_lookup(name);
                f.lib = 0;
                f.sym = 0;
                have = f.addr != 0;
            } else
                have = foreign_find(l->needs[i], name, 1, &f);
        }
    } else if (!make_scope(l)) {
        for (i = 0; !have && i < l->nscope; i++)
            if ((s = lib_sym(l->scope[i], name, 0)) != 0) {
                found(&f, l->scope[i], s);
                have = 1;
            }
    }
    if (have)
        p = found_addr(&f);
    else
        dl_err("undefined symbol", name);
    pthread_mutex_unlock(&dl_lock);
    return p;
}

void *dlsym(void *handle, const char *name)
{
    return sym_for(handle, name, (u8 *)__builtin_return_address(0));
}

void *dlvsym(void *handle, const char *name, const char *version)
{
    (void)version;
    return sym_for(handle, name, (u8 *)__builtin_return_address(0));
}

void *dlmopen(long ns, const char *path, int flags)
{
    (void)ns;
    return dlopen(path, flags);
}

static void mark_from(Lib *l)
{
    int i;
    if (l->mark)
        return;
    l->mark = 1;
    for (i = 0; i < l->nneeds; i++)
        mark_from(l->needs[i]);
}

/* One request for the object less. With none left, the objects that only it brought are taken down: their
   destructors run (the last initialised first), they are unmapped, and their thread-local modules are dead.
   An object stays if the program started with it, if it was opened RTLD_GLOBAL or RTLD_NODELETE, if it was built
   for the GNU C library, or if something that stays needs it. */
int dlclose(void *handle)
{
    Lib *l = (Lib *)handle, *o, *next, *dead = 0;
    int i, k, any = 0;
    if (!l || l == RTLD_NEXT) {
        dl_err("dlclose of no object", 0);
        return -1;
    }
#ifdef __mcc_windows__
    if (__win_dlhandle(handle))
        return __win_dlclose(handle);
#endif
    pthread_mutex_lock(&dl_lock);
    if (l->libc || l->is_app || !l->refs || --l->refs)
        goto out;
    for (o = libs; o; o = o->l_next)
        o->mark = 0;
    self_lib.mark = 1;
    for (o = libs; o; o = o->l_next)
        if (!o->root || o->refs || o->nodelete || o->global || o->foreign)
            mark_from(o);
    for (o = libs; o; o = o->l_next)
        any |= !o->mark;
    if (!any)
        goto out;
    for (i = ninited; i > 0; i--)
        if (!inited[i - 1]->mark)
            run_fini(inited[i - 1]);
    for (i = k = 0; i < ninited; i++)
        if (inited[i]->mark)
            inited[k++] = inited[i];
    ninited = k;
    debug_list(RT_DELETE);
    for (o = libs; o; o = next) {
        next = o->l_next;
        if (o->mark) {
            if (o->root && !o->root->mark)
                o->root = 0; /* (what brought it is going; it stays for good) */
            continue;
        }
        if (dl_debug())
            fprintf(stderr, "dl: %s is unloaded\n", o->path);
        list_remove(o);
        if (o->tls_mod)
            __tls_mods[o->tls_mod].dead = 1;
        o->l_next = dead;
        dead = o;
    }
    for (o = dead; o; o = next) {
        next = o->l_next;
        unmap(o);
    }
    debug_list(RT_CONSISTENT);
out:
    pthread_mutex_unlock(&dl_lock);
    return 0;
}

char *dlerror(void)
{
    if (!dl_failed)
        return 0;
    dl_failed = 0;
    return dl_msg;
}

static Lib *lib_at(const void *addr)
{
    Lib *l;
    for (l = libs; l; l = l->l_next)
        if ((const u8 *)addr >= l->lo && (const u8 *)addr < l->lo + l->span)
            return l;
    return 0;
}

int dladdr(const void *addr, Dl_info *info)
{
    Lib *l;
    u32 i, n;
    Sym *best = 0;
    pthread_mutex_lock(&dl_lock);
    l = lib_at(addr);
    if (l) {
        info->dli_fname = l->path;
        info->dli_fbase = l->lo;
        info->dli_sname = 0;
        info->dli_saddr = 0;
        n = l->symtab ? lib_nsyms(l) : 0;
        for (i = 1; i < n; i++) {
            Sym *s = &l->symtab[i];
            u8 *at = l->base + s->value;
            if (!s->shndx || !s->value || (s->info & 15) == 6 || at > (const u8 *)addr)
                continue;
            if (s->size ? (const u8 *)addr >= at + s->size : at != (const u8 *)addr)
                continue;
            if (!best || s->value > best->value)
                best = s;
        }
        if (best) {
            info->dli_sname = l->strtab + best->name;
            info->dli_saddr = l->base + best->value;
        }
    }
    pthread_mutex_unlock(&dl_lock);
    return l != 0;
}

/* Every object's program headers. In a static program the program itself is not in the list: it comes first,
   from what the kernel said of it. */
int dl_iterate_phdr(int (*fn)(struct dl_phdr_info *info, size_t size, void *data), void *data)
{
    struct dl_phdr_info info;
    Lib *l;
    int r = 0;
    pthread_mutex_lock(&dl_lock);
    if (!dl_dynamic && __auxv) {
        unsigned long *a, phdr = 0, phnum = 0;
        size_t k;
        for (a = __auxv; a[0]; a += 2) {
            if (a[0] == 3)
                phdr = a[1];
            else if (a[0] == 5)
                phnum = a[1];
        }
        memset(&info, 0, sizeof info);
        info.dlpi_name = "";
        info.dlpi_phdr = (const Elf64_Phdr *)phdr;
        info.dlpi_phnum = (Elf64_Half)phnum;
        for (k = 0; k < phnum; k++)
            if (info.dlpi_phdr[k].p_type == PT_PHDR)
                info.dlpi_addr = phdr - info.dlpi_phdr[k].p_vaddr;
        info.dlpi_adds = dl_adds + 1;
        info.dlpi_subs = dl_subs;
        info.dlpi_tls_modid = __tls_mods[1].memsz ? 1 : 0;
        info.dlpi_tls_data = info.dlpi_tls_modid ? __tls_tp() - __tls_mods[1].off : 0;
        r = phdr ? fn(&info, sizeof info, data) : 0;
    }
    for (l = libs; l && !r; l = l->l_next) {
        memset(&info, 0, sizeof info);
        info.dlpi_addr = (u64)l->base;
        info.dlpi_name = l->is_app ? "" : l->path;
        info.dlpi_phdr = (const Elf64_Phdr *)l->phdr;
        info.dlpi_phnum = (Elf64_Half)l->phnum;
        info.dlpi_adds = dl_adds + !dl_dynamic;
        info.dlpi_subs = dl_subs;
        info.dlpi_tls_modid = l->tls_mod;
        if (l->tls_mod && __tls_mods[l->tls_mod].off)
            info.dlpi_tls_data = __tls_tp() - __tls_mods[l->tls_mod].off;
        r = fn(&info, sizeof info, data);
    }
    pthread_mutex_unlock(&dl_lock);
    return r;
}

#ifdef __MCC_LIBC_SO__
/* ---- the start of a dynamically linked program ----
   The kernel maps the program and this library, and starts this library at _dlstart with the stack as a
   program gets it. (The library may also be run as a command, with the program as its argument.) */
extern char __ehdr_start[] __attribute__((visibility("hidden")));
extern Dyn _DYNAMIC[] __attribute__((visibility("hidden")));
char *__tls_main_area(void);
void __tls_main_enter(char *tp);
__attribute__((visibility("hidden"))) void *__dl_start(long *sp, long **newsp);

__asm__(".text\n"
        ".globl _dlstart\n"
        ".type _dlstart, @function\n"
        "_dlstart:\n"
        " xorl %ebp, %ebp\n"
        " movq %rsp, %rdi\n"
        " andq $-16, %rsp\n"
        " subq $16, %rsp\n"
        " movq %rsp, %rsi\n"
        " call __dl_start\n"
        " movq (%rsp), %rsp\n" /* the stack as the program expects it: its argument count on top */
        " xorl %edx, %edx\n"   /* (nothing for the program to register with atexit) */
        " jmp *%rax\n"
        ".size _dlstart, . - _dlstart\n");

static Lib ldso_lib, app_lib;

static void dl_fatal(const char *what, const char *arg)
{
    static const char pre[] = "ld-mcc: ";
    write(2, pre, sizeof pre - 1);
    write(2, what, strlen(what));
    if (arg) {
        write(2, ": ", 2);
        write(2, arg, strlen(arg));
    }
    write(2, "\n", 1);
    _exit(127);
}

static void *dl_main(long *sp, long **newsp, u8 *base)
{
    int argc = (int)sp[0], skip = 0, i, list = 0, secure = 0;
    char **argv = (char **)(sp + 1), **envp = argv + argc + 1, **e;
    unsigned long *aux, *a, phdr = 0, phnum = 0, entry = 0;
    const char *execfn = 0, *preload = 0;
    Ehdr *eh = (Ehdr *)base;
    Lib *l;
    Dyn *d;
    char *fs, *area, *tp, *newfs;
    size_t boot_size;

    for (e = envp; *e; e++)
        ;
    aux = (unsigned long *)(e + 1);
    for (a = aux; a[0]; a += 2) {
        if (a[0] == 3)
            phdr = a[1];
        else if (a[0] == 5)
            phnum = a[1];
        else if (a[0] == 9)
            entry = a[1];
        else if (a[0] == 23)
            secure = a[1] != 0; /* (nothing of the library's that others see can be written yet) */
        else if (a[0] == 31)
            execfn = (const char *)a[1];
    }
    dl_dynamic = 1;
    ldso = &ldso_lib;
    ldso->base = base;
    ldso->phdr = (Phdr *)(base + eh->phoff);
    ldso->phnum = eh->phnum;
    ldso->path = (char *)"libc.so";
    ldso->global = ldso->ready = 1;
    decode(ldso);
    ldso->foreign = 0;
    /* the library's own names, and a place for its thread-local objects (errno) until the real one is known */
    boot_tls = (ldso->tls_memsz + ldso->tls_align - 1) & ~(ldso->tls_align - 1);
    boot_size = (boot_tls + 4095 + __TCB_SIZE + 4096) & ~(size_t)4095;
    area = (char *)(__syscall)(9, 0, (long)boot_size, 3, 0x22, -1, 0);
    if ((unsigned long)area > (unsigned long)-4096)
        (__syscall)(60, 127, 0, 0, 0, 0, 0);
    fs = area + ((boot_tls + 4095) & ~(size_t)4095);
    memcpy(fs - boot_tls, base + ldso->tls_vaddr, ldso->tls_filesz);
    *(char **)fs = fs;
    relocate(ldso, ldso->rela, ldso->nrela, 1);
    relocate(ldso, ldso->jmprel, ldso->njmprel, 1);
    (__syscall)(158, 0x1002, (long)fs, 0, 0, 0, 0); /* arch_prctl(ARCH_SET_FS) */
    /* from here on the library works: errno, malloc, stdio */
    environ = envp;
    __auxv = aux;
    __libc_secure = secure;
    dl_failed = 0;

    if (!phdr || phdr == (unsigned long)ldso->phdr) {
        /* run as a command: ld-mcc-x86_64.so.1 [--library-path DIRS] [--preload OBJECTS] [--list] PROGRAM [ARGUMENT...] */
        skip = 1;
        while (skip < argc && argv[skip][0] == '-' && argv[skip][1] == '-') {
            if (!strcmp(argv[skip], "--library-path") && skip + 1 < argc)
                library_path = argv[skip + 1], skip += 2;
            else if (!strcmp(argv[skip], "--preload") && skip + 1 < argc)
                preload = argv[skip + 1], skip += 2;
            else if (!strcmp(argv[skip], "--list"))
                list = 1, skip++;
            else if (!strcmp(argv[skip], "--")) {
                skip++;
                break;
            } else
                dl_fatal("unknown option", argv[skip]);
        }
        if (skip >= argc)
            dl_fatal("usage: ld-mcc-x86_64.so.1 [--library-path DIRS] [--preload OBJECTS] [--list] PROGRAM [ARGUMENT...]\n"
                     "the loader of dynamically linked programs, and their C library (libc.so)", 0);
        if (execfn)
            ldso->path = (char *)execfn;
        app = map(argv[skip], 1);
        if (!app)
            dl_fatal(dl_msg, 0);
        entry = (unsigned long)(app->base + app->entry);
        for (a = aux; a[0]; a += 2) {
            if (a[0] == 3)
                a[1] = (unsigned long)app->phdr;
            else if (a[0] == 5)
                a[1] = (unsigned long)app->phnum;
            else if (a[0] == 9)
                a[1] = entry;
            else if (a[0] == 7)
                a[1] = (unsigned long)base;
            else if (a[0] == 31)
                a[1] = (unsigned long)argv[skip];
        }
    } else {
        app = &app_lib;
        app->phdr = (Phdr *)phdr;
        app->phnum = (int)phnum;
        for (i = 0; i < app->phnum; i++) {
            if (app->phdr[i].type == PT_PHDR)
                app->base = (u8 *)phdr - app->phdr[i].vaddr;
        }
        for (i = 0; i < app->phnum; i++)
            if (app->phdr[i].type == PT_INTERP)
                ldso->path = (char *)(app->base + app->phdr[i].vaddr);
        app->path = (char *)(execfn ? execfn : argc > 0 ? argv[0] : "");
        if (!decode(app))
            dl_fatal("the program has no dynamic section", app->path);
        app->foreign = 0;
    }
    ldso->l_name = ldso->path;
    app->l_name = (char *)"";
    app->is_app = 1;
    app->global = 1;
    dl_argc = argc - skip;
    dl_argv = argv + skip;
    if (!app->mapped)
        list_add(app);
    else if (libs != app)
        list_add(app);

    /* the objects asked for ahead of the program's own (LD_PRELOAD), then what the program needs */
    if (!preload && !__libc_secure)
        preload = getenv("LD_PRELOAD");
    while (preload && *preload) {
        char name[1024];
        size_t n = strcspn(preload, ": ");
        if (n && n < sizeof name) {
            memcpy(name, preload, n);
            name[n] = 0;
            if (!open_lib(name, 0))
                dl_fatal(dl_msg, "(preloaded)");
        }
        preload += n;
        while (*preload == ':' || *preload == ' ')
            preload++;
    }
    if (load_needs(libs))
        dl_fatal(dl_msg, 0);
    if (!ldso_listed) {
        ldso_listed = 1;
        list_add(ldso);
    }
    for (l = libs; l; l = l->l_next)
        l->global = 1;
    if (list) {
        for (l = libs; l; l = l->l_next)
            if (!l->is_app)
                printf("\t%s => %s (%p)\n", l->soname ? l->soname : base_name(l->path), l->path, (void *)l->base);
        exit(0);
    }

    /* thread-local storage: the program is module 1, at the thread pointer; the others below it in order */
    if (app->tls_memsz) {
        if (tls_register(app, 1))
            dl_fatal(dl_msg, 0);
    } else
        __tls_add("", 0, 0, 1, 0);
    for (l = libs; l; l = l->l_next)
        if (tls_register(l, 1))
            dl_fatal(dl_msg, 0);
    __tls_freeze(2048);

    /* relocation: what is needed before what needs it, the program last (it copies data out of the objects); then
       this library once more, now that the names it uses may be the program's, and its thread-local objects move
       to their place in the first thread's area */
    for (l = libs_tail; l; l = l->l_prev) {
        if (l == ldso)
            continue;
        if (relocate(l, l->rela, l->nrela, 0) || relocate(l, l->jmprel, l->njmprel, 0))
            dl_fatal(dl_msg, 0);
        l->ready = 1;
    }
    tp = __tls_main_area();
    newfs = tp + __tls.bias + __tls.memsz - __TCB_SIZE;
    memcpy(newfs - __tls_mods[ldso->tls_mod].off, fs - boot_tls, ldso->tls_memsz);
    if (relocate(ldso, ldso->rela, ldso->nrela, 0) || relocate(ldso, ldso->jmprel, ldso->njmprel, 0))
        dl_fatal(dl_msg, 0);
    __tls_main_enter(tp);
    (__syscall)(11, (long)area, (long)boot_size, 0, 0, 0, 0); /* munmap */
    __libc_dynamic = 1;
    __exit_hook = fini_all;

    for (d = app->dyn; d->tag; d++)
        if (d->tag == DT_DEBUG)
            d->val = (u64)&_r_debug;
    for (l = libs; l; l = l->l_next)
        protect(l);
    _r_debug.r_ldbase = (u64)base;
    debug_list(RT_CONSISTENT);

    /* initialisers: the program's early ones, then every object after what it needs, the program last */
    for (i = 0; i < (int)app->npreinit; i++)
        ((void (*)(int, char **, char **))app->preinit_array[i])(dl_argc, dl_argv, environ);
    run_init(ldso);
    for (l = libs; l; l = l->l_next)
        if (l != app)
            run_init(l);
    run_init(app);

    sp[skip] = argc - skip;
    *newsp = sp + skip;
    return (void *)entry;
}

void *__dl_start(long *sp, long **newsp)
{
    u8 *base = (u8 *)__ehdr_start;
    Dyn *d;
    Rela *rela = 0;
    size_t n = 0, i;
    /* before anything else: the addresses inside this library itself, which is wherever the kernel put it */
    for (d = _DYNAMIC; d->tag; d++) {
        if (d->tag == DT_RELA)
            rela = (Rela *)(base + d->val);
        else if (d->tag == DT_RELASZ)
            n = d->val / sizeof(Rela);
    }
    for (i = 0; i < n; i++)
        if ((u32)rela[i].info == R_RELATIVE)
            *(u64 *)(base + rela[i].offset) = (u64)(base + rela[i].addend);
    return dl_main(sp, newsp, base);
}
#endif
#else
extern int __dl_nothing_here;
#endif

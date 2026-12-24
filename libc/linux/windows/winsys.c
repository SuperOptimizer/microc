/* winsys.c - the system calls of x86-64 Linux that this library makes, on Windows' kernel32.
   Everything above __syscall is the Linux library unchanged. A program is one image at a fixed address (mcc's pe.c);
   the loader fills in __win_iat, and every other entry point is found by name. Text is UTF-8, paths may use either
   slash and a drive ("C:/x"); /tmp is %TEMP%, /dev/null NUL, /mnt/c/x and /c/x C:\x. This file: descriptors, files,
   paths, the start, and the table of calls; winmem.c, winsig.c, winproc.c, winnet.c, winlock.c and winvirt.c the rest. */
#include "win.h"
#include <termios.h>

void *__win_iat[3] = {(void *)1, 0, 0}; /* GetProcAddress, LoadLibraryA (in .data: the loader writes them) */
const long __w_inherit[3] = {24, 0, 1};
void __libc_start(long *sp);
extern const char __ehdr_start[];

static void *entry(void *mod, const char *name) { return (void *)KP(__win_iat[0], L(mod), L(name)); }
[[noreturn]] static void missing(void *kernel32, const char *name)
{
    static const char msg[] = "libc: a Windows entry point is missing: ";
    U4 did;
    void *w = entry(kernel32, "WriteFile"), *g = entry(kernel32, "GetStdHandle");
    const long h = KP(g, -12);
    KP(w, h, L(msg), sizeof msg - 1, L(&did), 0);
    KP(w, h, L(name), L(strlen(name)), L(&did), 0);
    KP(w, h, L("\n"), 1, L(&did), 0);
    __builtin_trap();
}
static void *mods[3];
void *__win_sym(const char *name)
{
    static const char *const names[3] = {"kernel32.dll", "kernelbase.dll", "ntdll.dll"};
    for (int i = 0; i < 3; i++) {
        if (!mods[i]) mods[i] = (void *)KP(__win_iat[1], L(names[i]));
        void *p = entry(mods[i], name);
        if (p) return p;
    }
    missing(mods[0], name);
}
const char *__w_forked_dlls[8];
static volatile int dll_lock;
void *__win_dllsym(const char *dll, const char *name)
{
    void *m = (void *)KP(__win_iat[1], L(dll)), *p = m ? entry(m, name) : 0;
    if (!p) { __win_sym("GetStdHandle"); missing(mods[0], name); }
    __lock(&dll_lock);
    for (int i = 0; i < 8; i++) { /* (a forked child loads them too) */
        if (!__w_forked_dlls[i]) { __w_forked_dlls[i] = dll; break; }
        if (!strcmp(__w_forked_dlls[i], dll)) break;
    }
    __unlock(&dll_lock);
    return p;
}

long __w_errno(U4 e)
{
    switch (e) {
    case 2: case 3: case 15: case 53: case 67: case 123: case 126: case 161: return -ENOENT;
    case 4: return -EMFILE;
    case 5: case 19: case 32: case 33: return -EACCES;
    case 6: return -EBADF;
    case 8: case 14: case 1455: case 1450: return -ENOMEM;
    case 17: return -EXDEV;
    case 38: return 0;
    case 39: case 112: return -ENOSPC;
    case 50: case 120: return -EOPNOTSUPP;
    case 80: case 183: return -EEXIST;
    case 87: case 131: return -EINVAL;
    case 109: case 232: case 233: return -EPIPE;
    case 145: return -ENOTEMPTY;
    case 158: return -ENOLCK;
    case 206: return -ENAMETOOLONG;
    case 267: return -ENOTDIR;
    case 995: return -EINTR;
    case 998: case 1784: return -EFAULT;
    case 1142: return -EMLINK;
    case 1224: return -EBUSY;
    case 1314: return -EPERM;
    case 1921: case 1920: return -ELOOP;
    case 4390: return -EINVAL;
    default: return -EIO;
    }
}
long __w_err(void) { return __w_errno(__w_last()); }
/* what a virus scanner or an indexer does to a file just written passes in a moment: again, up to about a tenth of a second */
static int busy(U4 e, int *tries)
{
    if ((e != 32 && e != 5 && e != 303) || *tries >= 6) return 0;
    if (e == 5 && *tries >= 2) return 0;
    K(Sleep, 1 << ++*tries);
    return 1;
}

/* ---- descriptors: a number names an open file (dup shares it) ---- */
struct fdtab __w_fds;
volatile int __w_fdlock;
static struct fdtab *tab(void) { const struct wth *t = ME(); return t && t->vf ? t->vf->fds : &__w_fds; }

int __w_fdput(struct ofd *o, int from, int cloexec)
{
    struct fdtab *t = tab();
    if (from < 0 || from >= NFD) return -EINVAL;
    __lock(&__w_fdlock);
    for (int i = from; i < NFD; i++)
        if (!t->o[i]) { t->o[i] = o; t->cloexec[i] = (unsigned char)cloexec; if (i >= t->top) t->top = i + 1; __unlock(&__w_fdlock); return i; }
    __unlock(&__w_fdlock);
    return -EMFILE;
}
struct ofd *__w_fd(long fd)
{
    struct ofd *o = 0;
    struct fdtab *t = tab();
    if (fd < 0 || fd >= NFD) return 0;
    __lock(&__w_fdlock);
    if ((o = t->o[fd])) __atomic_fetch_add(&o->refs, 1, __ATOMIC_SEQ_CST);
    __unlock(&__w_fdlock);
    return o;
}
void __w_drop(struct ofd *o)
{
    if (__atomic_fetch_sub(&o->refs, 1, __ATOMIC_SEQ_CST) != 1) return;
    if (o->find) K(FindClose, o->find);
    if (o->par && o->par != BAD) K(CloseHandle, o->par);
    if (o->h && o->h != BAD) { if (o->kind == F_SOCK) __w_sock_close(o->h); else K(CloseHandle, o->h); }
    if (o->tok) K(CloseHandle, o->tok), K(CloseHandle, o->tab);
    __w_free(o->path);
    if (o->mem) __w_munmap((char *)o->mem, L(sizeof *o->mem) + o->mem->len);
    __w_free(o);
}
long __w_fdnew(long h, int kind, int flags, W *path)
{
    struct ofd *o = __w_alloc(sizeof *o);
    if (!o) return -ENOMEM;
    o->h = h; o->kind = kind; o->flags = flags & ~02000000; o->path = path; o->refs = 1;
    const int fd = __w_fdput(o, 0, (flags & 02000000) != 0);
    if (fd < 0) __w_drop(o);
    return fd;
}
long __w_close(long fd)
{
    struct fdtab *t = tab();
    if (fd < 0 || fd >= NFD) return -EBADF;
    __lock(&__w_fdlock);
    struct ofd *o = t->o[fd];
    t->o[fd] = 0;
    __unlock(&__w_fdlock);
    if (!o) return -EBADF;
    __w_drop(o);
    return 0;
}
void __w_fd_fork(void)
{
    __w_fdlock = dll_lock = 0;
    for (int i = 0; i < __w_fds.top; i++) if (__w_fds.o[i]) { struct ofd *o = __w_fds.o[i]; o->par = o->find = 0; o->lock = 0; }
}

/* ---- paths ---- */
size_t __w_len(const W *s) { size_t n = 0; while (s[n]) n++; return n; }
W *__w_dup(const W *s) { const size_t n = (__w_len(s) + 1) * 2; W *d = __w_alloc(n); if (d) memcpy(d, s, n); return d; }
static int letter(char c) { return (c | 32) >= 'a' && (c | 32) <= 'z'; }
static int slash(char c) { return c == '/' || c == '\\'; }
/* a name as Windows takes it. Characters its files cannot have lie in the private range, 0xF000 and up, as in WSL's */
long __w_path(long dir, const char *p, W *out)
{
    W t[PATHW];
    int n = 0;
    if (!p) return -EFAULT;
    if (!*p) return -ENOENT;
    /* a directory put before a path that had its drive already: "dir/C:/x" */
    for (const char *q = p; *q; q++) if (slash(q[0]) && letter(q[1]) && q[2] == ':' && slash(q[3])) p = q + 1;
    if (!strcmp(p, "/dev/null")) { memcpy(out, (const W[]){'\\', '\\', '.', '\\', 'N', 'U', 'L', 0}, 16); return 0; }
    if (!strcmp(p, "/proc/self/exe")) { K(GetModuleFileNameW, 0, L(out), PATHW); return 0; }
    if (!strncmp(p, "/dev/shm", 8) && (!p[8] || p[8] == '/')) {
        n = (int)K(GetTempPathW, PATHW, L(t));
        memcpy(t + n, (const W[]){'m', 'c', 'c', '-', 's', 'h', 'm', 0}, 16); n += 7;
        K(CreateDirectoryW, L(t), 0);
        t[n++] = '\\';
        p += p[8] ? 9 : 8;
    } else if (!strncmp(p, "/tmp", 4) && (!p[4] || p[4] == '/')) {
        n = (int)K(GetTempPathW, PATHW, L(t));
        p += p[4] ? 5 : 4;
    } else if (!strcmp(p, "/etc/hosts")) {
        n = (int)K(GetSystemDirectoryW, L(t), PATHW);
        p = "/drivers/etc/hosts";
    } else if (!strncmp(p, "/mnt/", 5) && letter(p[5]) && (!p[6] || p[6] == '/')) {
        t[0] = (W)p[5]; t[1] = ':'; t[2] = '\\'; n = 3;
        p += p[6] ? 7 : 6;
    } else if (p[0] == '/' && letter(p[1]) && (!p[2] || p[2] == '/')) {
        t[0] = (W)p[1]; t[1] = ':'; t[2] = '\\'; n = 3;
        p += p[2] ? 3 : 2;
    } else if (letter(p[0]) && p[1] == ':' && (!p[2] || slash(p[2]))) {
        t[0] = (W)p[0]; t[1] = ':'; t[2] = '\\'; n = 3;
        p += p[2] ? 3 : 2;
    } else if (dir != -100 && !slash(p[0])) {
        struct ofd *o = __w_fd(dir);
        if (!o) return -EBADF;
        if (o->kind != F_DIR) { __w_drop(o); return -ENOTDIR; }
        n = (int)__w_len(o->path);
        memcpy(t, o->path, (size_t)n * 2);
        t[n++] = '\\';
        __w_drop(o);
    } else if (slash(p[0]) && slash(p[1])) { t[0] = t[1] = '\\'; n = 2; p += 2; }
    if (*p) {
        const long m = K(MultiByteToWideChar, 65001, 0, L(p), -1, L(t + n), PATHW - n);
        if (!m) return -ENAMETOOLONG;
    } else t[n] = 0;
    for (W *q = t + n; *q; q++) {
        if (*q == '/') *q = '\\';
        else if (*q < 32 || *q == ':' || *q == '*' || *q == '?' || *q == '"' || *q == '<' || *q == '>' || *q == '|') *q |= 0xF000;
        /* (a point or a space at a name's end, which Windows would drop) */
        else if ((*q == '.' || *q == ' ') && (!q[1] || q[1] == '/' || q[1] == '\\') && q > t + n && q[-1] != '\\' &&
                 !(*q == '.' && q[-1] == '.' && (q == t + n + 1 || q[-2] == '\\'))) *q |= 0xF000;
    }
    if (t[0] == '\\' && t[1] == '\\' && (t[2] == '.' || t[2] == ('?' | 0xF000)) && t[3] == '\\') { /* \\?\ and \\.\ as they are */
        for (W *q = t; *q; q++) if (*q >= 0xF000 && *q < 0xF080) *q &= 0xFF;
        memcpy(out, t, (__w_len(t) + 1) * 2);
        return 0;
    }
    const long m = K(GetFullPathNameW, L(t), PATHW - 8, L(out), 0);
    if (!m) return __w_err();
    if (m >= PATHW - 8) return -ENAMETOOLONG;
    if (m >= 240 && out[1] == ':') {
        memmove(out + 4, out, (size_t)(m + 1) * 2);
        out[0] = out[1] = out[3] = '\\'; out[2] = '?';
    }
    return 0;
}
long __w_utf8(const W *s, char *out, long cap)
{
    W t[PATHW];
    size_t i;
    int unc = 0;
    if (s[0] == '\\' && s[1] == '\\' && s[2] == '?' && s[3] == '\\') { s += 4; if (s[0] == 'U' && s[1] == 'N' && s[2] == 'C') s += 3, unc = 1; }
    if (unc) { t[0] = '\\'; memcpy(t + 1, s, (__w_len(s) + 1) * 2); s = t; }
    for (i = 0; s[i] && i < PATHW - 1; i++) t[i] = s[i] == '\\' ? '/' : s[i] > 0xF000 && s[i] < 0xF080 ? s[i] & 0xFF : s[i];
    t[i] = 0;
    const long n = K(WideCharToMultiByte, 65001, 0, L(t), -1, L(out), cap, 0, 0);
    return n ? n : -ERANGE;
}

/* Symbolic links: Windows' own where the user may make them (its developer mode); else the kind WSL has
   (IO_REPARSE_TAG_LX_SYMLINK: the target as it was given), which Windows does not follow itself: followed here. */
#define LX_LINK 0xA000001Du
/* a symbolic link's target, or an error: how long it is */
__attribute__((noinline)) static long link_target(const W *w, char *out, long cap)
{
    struct { U4 tag; unsigned short len, r0, so, sl, po, pl; union { struct { U4 flags; W s[4096]; } l; W j[4096]; } u; } b;
    U4 got = 0;
    const long h = K(CreateFileW, L(w), 0, 7, 0, 3, 0x02200000, 0);
    if (h == BAD) return __w_err();
    const int ok = (int)K(DeviceIoControl, h, 0x900A8, 0, 0, L(&b), sizeof b, L(&got), 0);
    K(CloseHandle, h);
    if (!ok) return -EINVAL;
    const W *s;
    if (b.tag == LX_LINK) { /* (after the header: a version, then the bytes) */
        const long n = (long)b.len - 4;
        if (n < 0 || n >= cap) return -ERANGE;
        memcpy(out, (char *)&b + 12, (size_t)n); out[n] = 0;
        return n;
    }
    if (b.tag == 0xA000000C) s = b.u.l.s; else if (b.tag == 0xA0000003) s = b.u.j; else return -EINVAL;
    unsigned o = b.pl ? b.po / 2u : b.so / 2u, l = b.pl ? b.pl / 2u : b.sl / 2u;
    W t[PATHW];
    if (l >= PATHW) return -ENAMETOOLONG;
    memcpy(t, s + o, l * 2); t[l] = 0;
    const W *q = t;
    if (q[0] == '\\' && q[1] == '?' && q[2] == '?' && q[3] == '\\') q += 4;
    const long n = __w_utf8(q, out, cap);
    return n < 0 ? n : n - 1;
}

static int is_lx(const W *w)
{
    struct { U4 attr, tag; } i = {0, 0};
    const U4 at = (U4)K(GetFileAttributesW, L(w));
    if (at == ~0u || !(at & 0x400)) return 0;
    const long h = K(CreateFileW, L(w), 0x80, 7, 0, 3, 0x02200000, 0);
    if (h == BAD) return 0;
    K(GetFileInformationByHandleEx, h, 9, L(&i), 8);
    K(CloseHandle, h);
    return i.tag == LX_LINK;
}
static long lx_make(const W *w, const char *target)
{
    struct { U4 tag; unsigned short len, r0; U4 version; char s[4096]; } b;
    const size_t n = strlen(target);
    U4 got;
    if (n >= sizeof b.s) return -ENAMETOOLONG;
    const long h = K(CreateFileW, L(w), 0x40000000L, 7, 0, 1, 0x02200000, 0);
    if (h == BAD) return __w_err();
    b.tag = LX_LINK; b.len = (unsigned short)(n + 4); b.r0 = 0; b.version = 2;
    memcpy(b.s, target, n);
    const long r = (int)K(DeviceIoControl, h, 0x900A4, L(&b), n + 12, 0, 0, L(&got), 0) ? 0 : __w_err();
    K(CloseHandle, h);
    if (r) K(DeleteFileW, L(w));
    return r;
}
/* w with the links of WSL's kind on its way replaced (last: also the last name) */
__attribute__((noinline)) static long follow(W *w, int last)
{
    W t[PATHW];
    char c[PATHW];
    for (int loops = 0; loops < 40; loops++) {
        size_t i = w[0] == '\\' ? 4 : 0, n = __w_len(w);
        int again = 0;
        for (i += 3; i <= n && !again; i++) {
            if (w[i] != '\\' && w[i]) continue;
            if (!w[i] && !last) break;
            const W was = w[i];
            w[i] = 0;
            if (is_lx(w)) {
                const long l = link_target(w, c, sizeof c);
                size_t k = i, m;
                if (l < 0) return l;
                W *rest = __w_dup(w + i + (was != 0));
                if (c[0] == '/' || (letter(c[0]) && c[1] == ':')) { const long e = __w_path(-100, c, t); if (e) return e; m = __w_len(t); }
                else {
                    while (k && w[k - 1] != '\\') k--;
                    memcpy(t, w, k * 2); m = k;
                    if (!K(MultiByteToWideChar, 65001, 0, L(c), -1, L(t + m), PATHW - m)) return -ENAMETOOLONG;
                    for (W *q = t + m; *q; q++) if (*q == '/') *q = '\\';
                    m = __w_len(t);
                }
                if (was && rest) { if (m + __w_len(rest) + 2 >= PATHW) return -ENAMETOOLONG; t[m++] = '\\'; memcpy(t + m, rest, (__w_len(rest) + 1) * 2); }
                __w_free(rest);
                if (!K(GetFullPathNameW, L(t), PATHW - 8, L(w), 0)) return __w_err();
                again = 1;
            } else w[i] = was;
        }
        if (!again) return 0;
    }
    return -ELOOP;
}
/* the name of what a call is about: links followed, the last one if asked */
long __w_name(long dir, const char *p, W *w, int last)
{
    const long e = __w_path(dir, p, w);
    if (e) return e;
    const U4 at = (U4)K(GetFileAttributesW, L(w));
    if (at == ~0u) { const U4 er = __w_last(); if (er == 2 || er == 53 || er == 123) return 0; }
    else if (!last || !(at & 0x400)) return 0;
    return follow(w, last);
}
static int is_fifo(const W *w, U4 at);
static long last_number(const char *p) { long v = 0; for (p = strrchr(p, '/') + 1; *p >= '0' && *p <= '9'; p++) v = v * 10 + *p - '0'; return v; }
static long open_dir(const W *w, long fl)
{
    if ((fl & 3) || (fl & 0100)) return -EISDIR;
    return __w_fdnew(0, F_DIR, (int)fl, __w_dup(w));
}
__attribute__((noinline)) static long do_open(long dir, const char *path, long fl, long mode)
{
    W w[PATHW];
    int tries = 0;
    if (!path) return -EFAULT;
    if (path[0] == '/') { const long v = __w_virtual(path); if (v != -ENOENT) return v < 0 ? v : v; }
    if (!strncmp(path, "/dev/fd/", 8) || !strncmp(path, "/proc/self/fd/", 14)) {
        /* a file is opened anew, at its beginning; of anything else there is only the one */
        struct ofd *o = __w_fd(last_number(path));
        char t[PATHW * 3];
        if (!o) return -ENOENT;
        const long k = (o->kind == F_FILE || o->kind == F_DIR) && o->path ? __w_utf8(o->path, t, sizeof t) : 0;
        __w_drop(o);
        return k > 0 ? __syscall(257, -100, L(t), fl, mode, 0, 0) : __syscall(32, last_number(path), 0, 0, 0, 0, 0);
    }
    const long e = __w_name(dir, path, w, !(fl & 0400000));
    if (e) return e;
    const U4 at = (U4)K(GetFileAttributesW, L(w));
    const int isdir = at != ~0u && (at & 16);
    if ((fl & 0200000) && at != ~0u && !isdir) return -ENOTDIR;
    if (isdir) return (fl & 0300) == 0300 ? -EEXIST : open_dir(w, fl);
    if (at != ~0u && (at & 0x400) && (fl & 0400000)) { char t[8]; const long l = link_target(w, t, sizeof t); if (l >= 0 || l == -ERANGE) return -ELOOP; }
    if (path[strlen(path) - 1] == '/') return at == ~0u ? -ENOENT : -ENOTDIR;
    const int acc = (int)(fl & 3);
    const int fifo = is_fifo(w, at);
    if (fifo && acc != 2) return -ENXIO;
    if (fifo) fl &= ~01000L;
    /* (append: the right to append alone makes every write go to the end, whoever holds the handle) */
    const long access = (acc != 1 ? 0x80000000L : 0) | (acc == 0 ? 0 : (fl & 02000) ? 0x120104L : 0x40000000L);
    const long disp = (fl & 0300) == 0300 ? 1 : (fl & 0100) ? 4 : 3;
    long h;
    for (;;) {
        h = K(CreateFileW, L(w), access, 7, L(__w_inherit), disp, (fl & 0100) && !(mode & 0200) ? 1 : 0x80, 0);
        if (h != BAD) break;
        const U4 er = __w_last();
        if (!busy(er, &tries)) return acc && er == 5 && at != ~0u && (at & 1) ? -EACCES : __w_errno(er);
    }
    const long type = K(GetFileType, h);
    if ((fl & 01000) && acc && type == 1 && at != ~0u) {
        long t = h, zero = 0;
        if (fl & 02000) t = K(CreateFileW, L(w), 0x40000000L, 7, 0, 3, 0x80, 0);
        const int ok = t != BAD && (int)K(SetFileInformationByHandle, t, 6, L(&zero), 8);
        const long r = ok ? 0 : __w_err();
        if (t != h && t != BAD) K(CloseHandle, t);
        if (r) { K(CloseHandle, h); return r; }
    }
    return __w_fdnew(h, fifo ? F_FIFO : type == 1 ? F_FILE : type == 3 ? F_PIPE : F_CHAR, (int)fl & ~01700, __w_dup(w));
}

/* ---- reading and writing. read and write go through the handle, whose position Windows shares with whoever else has
   the handle (dup, a child), pread and pwrite through a second, overlapped one: many at a time, the position left alone ---- */
struct ov { long a, b; U4 lo, hi; long ev; };
static long par_handle(struct ofd *o)
{
    if (o->par) return o->par;
    const long acc = ((o->flags & 3) != 1 ? 0x80000000L : 0) | ((o->flags & 3) ? 0x40000000L : 0);
    const long h = K(ReOpenFile, o->h, acc, 7, 0x40000000L);
    long none = 0;
    if (!__atomic_compare_exchange_n(&o->par, &none, h, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) && h != BAD) K(CloseHandle, h);
    return o->par;
}
static long prw(struct ofd *o, int wr, char *buf, long n, long pos)
{
    const long p = par_handle(o), h = p == BAD ? o->h : p, ev = p == BAD ? 0 : __w_ioev();
    long done = 0, keep = 0, r = 0;
    if (p == BAD) { __lock(&o->lock); K(SetFilePointerEx, h, 0, L(&keep), 1); }
    while (done < n) {
        const long k = n - done > 0x40000000 ? 0x40000000 : n - done;
        struct ov ov = {0, 0, (U4)(pos + done), (U4)((U8)(pos + done) >> 32), ev};
        U4 did = 0, e = 0;
        if (wr && __w_lazy(buf + done, k)) __w_lazy_commit(buf + done, k); /* (never touched: zeros) */
        int ok = (int)(wr ? K(WriteFile, h, L(buf + done), k, L(&did), L(&ov)) : K(ReadFile, h, L(buf + done), k, L(&did), L(&ov)));
        if (!ok && (e = __w_last()) == 997) {
            ok = (int)K(GetOverlappedResult, h, L(&ov), L(&did), 1);
            if (!ok) e = __w_last();
        }
        if (!ok) {
            if ((e == 998 || e == 1784) && __w_lazy_commit(buf + done, k)) continue;
            if (e != 38) r = __w_errno(e);
            break;
        }
        done += did;
        if (did < k) break;
    }
    if (p == BAD) { K(SetFilePointerEx, h, keep, 0, 0); __unlock(&o->lock); }
    return done ? done : r;
}
/* ---- FIFOs: a file (its attribute "system", its first bytes a mark) that holds a ring, the same for whoever opens it;
   the head is moved under a lock on the file. Who else has it open is not known, so it has no end of file, and only
   opening it for both reading and writing (as the pools of jobs of make do) is served: ENXIO otherwise ---- */
#define FIFO_CAP 65536
struct fifo { char magic[8]; U8 r, w; };
static const char fifo_magic[9] = "MCCFIFO1";
static long at_rw(long h, int wr, void *p, long n, long pos)
{
    struct ov ov = {0, 0, (U4)pos, (U4)((U8)pos >> 32), 0};
    U4 did = 0;
    if (!(int)(wr ? K(WriteFile, h, L(p), n, L(&did), L(&ov)) : K(ReadFile, h, L(p), n, L(&did), L(&ov)))) return __w_err();
    return (long)did == n ? 0 : -EIO;
}
static int is_fifo(const W *w, U4 at)
{
    struct fifo f;
    if (at == ~0u || (at & 0x414) != 4) return 0;
    const long h = K(CreateFileW, L(w), 0x80000000L, 7, 0, 3, 0x80, 0);
    if (h == BAD) return 0;
    const long r = at_rw(h, 0, &f, sizeof f, 0);
    K(CloseHandle, h);
    return !r && !memcmp(f.magic, fifo_magic, 8);
}
static long fifo_make(const W *w)
{
    struct fifo f = {{0}, 0, 0};
    const long h = K(CreateFileW, L(w), 0x40000000L, 7, 0, 1, 4, 0);
    if (h == BAD) return __w_err();
    memcpy(f.magic, fifo_magic, 8);
    const long r = at_rw(h, 1, &f, sizeof f, 0);
    K(CloseHandle, h);
    return r;
}
int __w_fifo_state(struct ofd *o)
{
    struct fifo f;
    if (at_rw(o->h, 0, &f, sizeof f, 0)) return 8;
    return (f.w != f.r ? 1 : 0) | (f.w - f.r < FIFO_CAP ? 4 : 0);
}
static long fifo_rw(struct ofd *o, int wr, char *buf, long n)
{
    long done = 0;
    if (!n) return 0;
    for (;;) {
        struct fifo f;
        long k = 0, r = 0;
        /* (looked at first without the lock, so that who waits is not in the way) */
        if (__w_fifo_state(o) & (wr ? 4 : 1)) {
            if ((r = __w_lock_range(o, 3, LOCKED, 1))) return done ? done : r;
            r = at_rw(o->h, 0, &f, sizeof f, 0);
            if (!r) {
                k = wr ? FIFO_CAP - (long)(f.w - f.r) : (long)(f.w - f.r);
                if (k > n - done) k = n - done;
                U8 *at = wr ? &f.w : &f.r;
                for (long i = 0; i < k && !r;) {
                    const long p = (long)((*at + (U8)i) % FIFO_CAP), m = k - i < FIFO_CAP - p ? k - i : FIFO_CAP - p;
                    r = at_rw(o->h, wr, buf + done + i, m, L(sizeof f) + p);
                    i += m;
                }
                *at += (U8)k;
                if (!r && k) r = at_rw(o->h, 1, &f, sizeof f, 0);
            }
            __w_lock_range(o, 8, LOCKED, 1);
            if (r) return done ? done : r;
            done += k;
        }
        if (wr ? done == n : done > 0) return done;
        if (o->flags & 04000) return done ? done : -EAGAIN;
        const struct timespec ms = {0, 2000000};
        if (__w_sleep(&ms) == -EINTR) return done ? done : -EINTR;
    }
}

static long pipe_info(long h, U4 *i) { long io[2]; return (int)K(NtQueryInformationFile, h, L(io), L(i), 40, 24); }
int __w_pipe_state(struct ofd *o)
{
    U4 avail = 0, i[10];
    if ((o->flags & 3) != 1) {
        if (!(int)K(PeekNamedPipe, o->h, 0, 0, 0, L(&avail), 0)) return __w_last() == 109 ? 0x10 : 1; /* POLLHUP */
        return avail ? 1 : 0;
    }
    if (pipe_info(o->h, i)) return 4;
    if (i[8] != 3) return 4 | 8; /* not connected: POLLERR */
    return i[7] ? 4 : 0;
}
/* The room that a pipe says it has is less by what a read that waits has asked for: a reader that waits for 64 KB makes an
   empty pipe look full to a writer that will not wait. So a reader waits with a read of nothing, which ends when there is
   something, and asks for no more than there is (and never for a whole pipe's worth, should another reader be faster). */
static long pipe_read(struct ofd *o, char *buf, long n)
{
    for (;;) {
        U4 avail = 0, did = 0, e;
        long k = n > 0x40000000 ? 0x40000000 : n;
        if (__w_sig()) return -EINTR;
        if ((int)K(PeekNamedPipe, o->h, 0, 0, 0, L(&avail), 0)) {
            if (!avail && (o->flags & 04000)) return -EAGAIN;
            if (k > avail) k = avail;
            if (k > 61440) k = 61440;
        } else if (__w_last() == 109) return 0;
        if ((int)K(ReadFile, o->h, L(buf), k, L(&did), 0) || (e = __w_last()) == 234 /* a part of a message */) { if (did) return did; continue; }
        if ((e == 998 || e == 1784) && __w_lazy_commit(buf, k)) continue;
        const long r = __w_errno(e);
        return r == -EPIPE ? 0 : r;
    }
}
static long console_read(struct ofd *o, char *buf, long n)
{
    U4 did = 0;
    if (n > 8192) n = 8192;
    for (;;) {
        if (!(int)K(ReadFile, o->h, L(buf), n, L(&did), 0)) return __w_err();
        if (did || !__w_sig()) break;
        return -EINTR; /* (^C ends the read with nothing) */
    }
    long k = 0;
    if (did && buf[0] == 26) return 0; /* ^Z */
    for (U4 i = 0; i < did; i++) if (buf[i] != '\r') buf[k++] = buf[i];
    return k;
}
long __w_rw(struct ofd *o, int wr, char *buf, long n)
{
    long done = 0;
    U4 did = 0;
    if (n < 0) return -EINVAL;
    if (o->flags & 010000000) return -EBADF; /* O_PATH */
    if (o->kind == F_SOCK) return __w_sock_rw(o, wr, buf, n, 0, 0, 0);
    if ((o->flags & 3) == (wr ? 0 : 1) && o->kind != F_CHAR) return o->kind == F_DIR ? -EISDIR : -EBADF;
    switch (o->kind) {
    case F_DIR: return -EISDIR;
    case F_FIFO: return fifo_rw(o, wr, buf, n);
    case F_DEV:
        if (wr) return o->pos == DEV_FULL ? -ENOSPC : n;
        if (o->pos == DEV_RANDOM) return __syscall(318, L(buf), n, 0, 0, 0, 0);
        memset(buf, 0, (size_t)n);
        return n;
    case F_MEM: {
        struct memf *m = o->mem;
        long at = __atomic_load_n(&m->pos, __ATOMIC_SEQ_CST), k;
        do {
            k = m->len - at;
            if (k > n) k = n;
            if (k < 0) k = 0;
        } while (!__atomic_compare_exchange_n(&m->pos, &at, at + k, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
        memcpy(buf, m->b + at * (k > 0), (size_t)k);
        return k;
    }
    case F_PIPE:
        if (!n) return 0;
        if (!wr) return pipe_read(o, buf, n);
        if (o->flags & 04000) { /* not blocking */
            U4 i[10];
            if (!(__w_pipe_state(o) & 0xc)) return -EAGAIN;
            if (!pipe_info(o->h, i) && i[8] == 3 && n > i[7]) n = i[7];
            if (!n) return -EAGAIN;
        }
        if (__w_sig()) return -EINTR;
        break;
    case F_CHAR:
        if (!wr) { U4 m; if ((int)K(GetConsoleMode, o->h, L(&m))) return n ? console_read(o, buf, n) : 0; }
        break;
    }
    while (done < n) {
        const long k = n - done > 0x40000000 ? 0x40000000 : n - done;
        did = 0;
        if (wr && __w_lazy(buf + done, k)) __w_lazy_commit(buf + done, k); /* (never touched: zeros) */
        if (!(int)(wr ? K(WriteFile, o->h, L(buf + done), k, L(&did), 0) : K(ReadFile, o->h, L(buf + done), k, L(&did), 0))) {
            const U4 e = __w_last();
            if ((e == 998 || e == 1784) && __w_lazy_commit(buf + done, k)) continue;
            const long r = __w_errno(e);
            if (done || (!wr && (r == -EPIPE || !r))) return done;
            if (wr && r == -EPIPE) __w_raise(SIGPIPE);
            return r;
        }
        done += did;
        if (!did || !wr || o->kind != F_FILE) { if (wr && did && done < n) continue; break; }
    }
    return done;
}
static long file_size(struct ofd *o) { long s = 0; return (int)K(GetFileSizeEx, o->h, L(&s)) ? s : -1; }
static long do_rw(long fd, int wr, char *buf, long n, long pos, int at)
{
    struct ofd *o = __w_fd(fd);
    long r;
    if (!o) return -EBADF;
    if (!at) r = __w_rw(o, wr, buf, n);
    else if (pos < 0 || n < 0) r = -EINVAL;
    else if (o->kind == F_FILE) r = (o->flags & 3) == (wr ? 0 : 1) ? -EBADF : prw(o, wr, buf, n, pos);
    else if (o->kind == F_MEM && !wr) { r = pos < o->mem->len ? o->mem->len - pos : 0; if (r > n) r = n; memcpy(buf, o->mem->b + (r ? pos : 0), (size_t)r); }
    else if (o->kind == F_DEV) r = __w_rw(o, wr, buf, n);
    else r = o->kind == F_DIR ? -EISDIR : -ESPIPE;
    __w_drop(o);
    return r;
}
struct iov { char *p; size_t n; };
static long do_rwv(long fd, int wr, const struct iov *v, long nv, long pos, int at)
{
    long t = 0, sum = 0;
    if (nv < 0 || nv > 1024) return -EINVAL;
    for (long i = 0; i < nv; i++) sum += L(v[i].n);
    if (wr && nv > 1 && sum <= 65536) { /* one write, as others see it */
        char b[4096], *m = sum <= L(sizeof b) ? b : __w_alloc((size_t)sum);
        if (m) {
            for (long i = 0; i < nv; i++) memcpy(m + t, v[i].p, v[i].n), t += L(v[i].n);
            t = do_rw(fd, 1, m, sum, pos, at);
            if (m != b) __w_free(m);
            return t;
        }
    }
    for (long i = 0; i < nv; i++) {
        if (!v[i].n) continue;
        const long r = do_rw(fd, wr, v[i].p, L(v[i].n), pos + t, at);
        if (r < 0) return t ? t : r;
        t += r;
        if (r < L(v[i].n)) break;
    }
    return t;
}
static long copy_fd(long in, long *offin, long out, long *offout, long n)
{
    long t = 0;
    char *b = __w_alloc(1 << 20);
    if (!b) return -ENOMEM;
    while (t < n) {
        const long k = n - t < 1 << 20 ? n - t : 1 << 20;
        const long r = do_rw(in, 0, b, k, offin ? *offin : 0, offin != 0);
        if (r <= 0) { if (!t) t = r; break; }
        const long w = do_rw(out, 1, b, r, offout ? *offout : 0, offout != 0);
        if (w < 0) { if (!t) t = w; break; }
        if (offin) *offin += w;
        if (offout) *offout += w;
        t += w;
        if (w < r) { if (!offin) __syscall(8, in, w - r, 1, 0, 0, 0); break; }
    }
    __w_free(b);
    return t;
}

/* ---- stat ---- */
struct finfo { U4 attr; U4 ct[2], at[2], wt[2]; U4 vol, szhi, szlo, nlink, ixhi, ixlo; };
static struct timespec ft(const U4 *t)
{
    const long v = (long)((U8)t[1] << 32 | t[0]) - 116444736000000000L;
    long s = v / 10000000, r = v % 10000000;
    if (r < 0) r += 10000000, s--;
    return (struct timespec){s, r * 100};
}
static long stat_h(long h, struct stat *st)
{
    struct finfo f;
    if (!(int)K(GetFileInformationByHandle, h, L(&f))) return __w_err();
    memset(st, 0, sizeof *st);
    st->st_dev = f.vol; st->st_ino = (U8)f.ixhi << 32 | f.ixlo; st->st_nlink = f.nlink;
    st->st_mode = (f.attr & 16 ? S_IFDIR | 0755 : S_IFREG | 0755) & (f.attr & 1 && !(f.attr & 16) ? ~0222u : ~0u);
    st->st_uid = st->st_gid = 1000;
    st->st_size = f.attr & 16 ? 4096 : (long)((U8)f.szhi << 32 | f.szlo);
    long sz[3] = {0, st->st_size, 0}; /* FILE_STANDARD_INFO: the space it takes */
    K(GetFileInformationByHandleEx, h, 1, L(sz), 24);
    st->st_blksize = 4096; st->st_blocks = (sz[0] + 511) / 512;
    st->st_atim = ft(f.at); st->st_mtim = ft(f.wt);
    U4 basic[10]; /* FILE_BASIC_INFO: its fourth time is the last change */
    st->st_ctim = (int)K(GetFileInformationByHandleEx, h, 0, L(basic), 40) ? ft(basic + 6) : st->st_mtim;
    return 0;
}
__attribute__((noinline)) static long do_stat(long dir, const char *path, struct stat *st, int nofollow)
{
    W w[PATHW];
    if (path && path[0] == '/') {
        if (!strcmp(path, "/dev/null")) { memset(st, 0, sizeof *st); st->st_mode = S_IFCHR | 0666; st->st_rdev = 0x103; st->st_nlink = 1; return 0; }
        const long v = __w_virtual(path);
        if (v >= 0) { const long r = __syscall(5, v, L(st), 0, 0, 0, 0); __w_close(v); return r; }
    }
    const long e = __w_name(dir, path, w, !nofollow);
    if (e) return e;
    long h = K(CreateFileW, L(w), 0x80, 7, 0, 3, 0x02000000 | (nofollow ? 0x00200000 : 0), 0);
    if (h == BAD) {
        const U4 er = __w_last();
        if (er == 2 && __w_len(w) + 5 < PATHW) { /* the program "x" is x.exe */
            memcpy(w + __w_len(w), (const W[]){'.', 'e', 'x', 'e', 0}, 10);
            h = K(CreateFileW, L(w), 0x80, 7, 0, 3, 0x02000000, 0);
        }
        if (h == BAD) return __w_errno(er);
    }
    long r = stat_h(h, st);
    K(CloseHandle, h);
    if (!r && is_fifo(w, (U4)K(GetFileAttributesW, L(w)))) st->st_mode = S_IFIFO | 0644, st->st_size = 0;
    if (!r && path[strlen(path) - 1] == '/' && !S_ISDIR(st->st_mode)) r = -ENOTDIR;
    if (!r && nofollow) {
        char t[PATHW];
        const U4 at = (U4)K(GetFileAttributesW, L(w));
        if (at != ~0u && (at & 0x400)) { const long l = link_target(w, t, sizeof t); if (l >= 0) st->st_mode = S_IFLNK | 0777, st->st_size = l; }
    }
    return r;
}
static long do_fstat(long fd, struct stat *st)
{
    struct ofd *o = __w_fd(fd);
    long r = 0;
    if (!o) return -EBADF;
    if (o->kind == F_FILE) r = stat_h(o->h, st);
    else if (o->kind == F_DIR) {
        const long h = K(CreateFileW, L(o->path), 0x80, 7, 0, 3, 0x02000000, 0);
        r = h == BAD ? __w_err() : stat_h(h, st);
        if (h != BAD) K(CloseHandle, h);
    } else {
        memset(st, 0, sizeof *st);
        st->st_mode = o->kind == F_PIPE || o->kind == F_FIFO ? S_IFIFO | 0600 : o->kind == F_SOCK ? S_IFSOCK | 0777 : o->kind == F_MEM ? S_IFREG | 0444 : S_IFCHR | 0620;
        st->st_blksize = 4096; st->st_nlink = 1; st->st_ino = (U8)o->h;
        if (o->kind == F_CHAR) st->st_rdev = 0x103;
    }
    __w_drop(o);
    return r;
}
__attribute__((noinline)) static long do_utimens(long dir, const char *path, const struct timespec *ts, long nofollow)
{
    U4 now[2], t[2][2];
    long h = BAD, r;
    struct ofd *o = 0;
    K(GetSystemTimePreciseAsFileTime, L(now));
    for (int i = 0; i < 2; i++) {
        if (!ts || ts[i].tv_nsec == 0x3fffffff) { t[i][0] = now[0]; t[i][1] = now[1]; }
        else if (ts[i].tv_nsec == 0x3ffffffe) t[i][0] = t[i][1] = 0;
        else { const long v = ts[i].tv_sec * 10000000 + ts[i].tv_nsec / 100 + 116444736000000000L; t[i][0] = (U4)v; t[i][1] = (U4)((U8)v >> 32); }
    }
    W w[PATHW];
    if (!path) {
        if (!(o = __w_fd(dir))) return -EBADF;
        if (!o->path) { __w_drop(o); return -EINVAL; }
        memcpy(w, o->path, (__w_len(o->path) + 1) * 2);
        __w_drop(o);
    } else if ((r = __w_name(dir, path, w, !nofollow))) return r;
    h = K(CreateFileW, L(w), 0x100, 7, 0, 3, 0x02000000 | (nofollow ? 0x00200000 : 0), 0);
    if (h == BAD) return __w_err();
    r = (int)K(SetFileTime, h, 0, t[0][0] | t[0][1] ? L(t[0]) : 0, t[1][0] | t[1][1] ? L(t[1]) : 0) ? 0 : __w_err();
    K(CloseHandle, h);
    return r;
}
__attribute__((noinline)) static long do_statfs(const W *w, U8 *s)
{
    U8 avail, total, free_;
    W root[PATHW];
    if ((U4)K(GetFileAttributesW, L(w)) == ~0u) return __w_err();
    if (!(int)K(GetVolumePathNameW, L(w), L(root), PATHW) || !(int)K(GetDiskFreeSpaceExW, L(root), L(&avail), L(&total), L(&free_))) return __w_err();
    memset(s, 0, 120);
    s[0] = 0x5346544e; s[1] = 4096; s[2] = total / 4096; s[3] = free_ / 4096; s[4] = avail / 4096;
    s[5] = s[6] = 1u << 30; s[8] = 255; s[9] = 4096;
    return 0;
}

/* ---- directories: linux_dirent64 records ---- */
struct fdata { U4 attr; U4 t[6]; U4 szhi, szlo, r0, r1; W name[260], alt[14]; U4 pad[4]; };
__attribute__((noinline)) static long do_getdents(long fd, char *buf, long cap)
{
    struct ofd *o = __w_fd(fd);
    struct fdata d;
    long n = 0, r;
    if (!o) return -EBADF;
    if (o->kind != F_DIR) { __w_drop(o); return -ENOTDIR; }
    __lock(&o->lock);
    while (!o->eof && n + 24 + 3 * 260 + 8 <= cap) { /* (a name of 260 units is at most 780 bytes) */
        if (!o->find) {
            W w[PATHW];
            const size_t l = __w_len(o->path);
            memcpy(w, o->path, l * 2);
            w[l] = '\\'; w[l + 1] = '*'; w[l + 2] = 0;
            r = K(FindFirstFileExW, L(w), 1, L(&d), 0, 0, 2);
            if (r == BAD) {
                o->eof = 1; r = __w_err();
                if (r == -ENOENT && (U4)K(GetFileAttributesW, L(o->path)) != ~0u) r = 0; /* (an empty drive) */
                __unlock(&o->lock); __w_drop(o); return r;
            }
            o->find = r;
            for (long i = 0; i < o->pos && !o->eof; i++) if (!(int)K(FindNextFileW, o->find, L(&d))) o->eof = 1; /* (after a fork) */
            if (o->eof) break;
        } else if (!(int)K(FindNextFileW, o->find, L(&d))) { o->eof = 1; break; }
        char *e = buf + n;
        for (W *q = d.name; *q; q++) if (*q > 0xF000 && *q < 0xF080) *q &= 0xFF;
        const long m = K(WideCharToMultiByte, 65001, 0, L(d.name), -1, L(e + 19), 3 * 260, 0, 0);
        const long len = (19 + m + 7) & ~7L;
        *(U8 *)e = 1; *(long *)(e + 8) = ++o->pos; *(unsigned short *)(e + 16) = (unsigned short)len;
        e[18] = (d.attr & 0x400) ? ((d.r0 == 0xA000000C || d.r0 == 0xA0000003 || d.r0 == LX_LINK) ? 10 : (d.attr & 16) ? 4 : 8) : (d.attr & 16) ? 4 : 8;
        n += len;
    }
    __unlock(&o->lock);
    __w_drop(o);
    return n;
}

/* ---- the console as a terminal ---- */
__attribute__((noinline)) static long do_ioctl(long fd, long req, long arg)
{
    struct ofd *o = __w_fd(fd);
    U4 m;
    long r = -ENOTTY;
    if (!o) return -EBADF;
    if (req == 0x5421) { if (*(int *)arg) o->flags |= 04000; else o->flags &= ~04000; r = 0; } /* FIONBIO */
    else if (req == 0x541B) { /* FIONREAD */
        U4 n = 0;
        r = 0;
        if (o->kind == F_PIPE) K(PeekNamedPipe, o->h, 0, 0, 0, L(&n), 0);
        else if (o->kind == F_SOCK) KD("ws2_32.dll", ioctlsocket, o->h, 0x4004667F, L(&n));
        else if (o->kind == F_FILE) { long pos = 0; K(SetFilePointerEx, o->h, 0, L(&pos), 1); n = (U4)(file_size(o) - pos); }
        else r = -ENOTTY;
        if (!r) *(U4 *)arg = n;
    } else if (o->kind == F_CHAR && (int)K(GetConsoleMode, o->h, L(&m))) {
        const int in = (o->flags & 3) == 0 || ((o->flags & 3) == 2 && !(m & 4));
        short s[11];
        switch (req) {
        case TCGETS: {
            struct termios *t = (void *)arg;
            memset(t, 0, 36);
            t->c_iflag = ICRNL | IXON; t->c_oflag = OPOST | ONLCR; t->c_cflag = CS8 | CREAD | 15;
            t->c_lflag = in ? ((m & 1) ? ISIG : 0) | ((m & 2) ? ICANON | IEXTEN : 0) | ((m & 4) ? ECHO | ECHOE | ECHOK : 0) : ISIG | ICANON | ECHO | IEXTEN;
            t->c_cc[VINTR] = 3; t->c_cc[VEOF] = 4; t->c_cc[VERASE] = 127; t->c_cc[VMIN] = 1;
            r = 0;
            break;
        }
        case TCSETS: case TCSETS + 1: case TCSETS + 2: {
            const struct termios *t = (const void *)arg;
            r = 0;
            if (!in) break;
            m &= ~7u;
            if (t->c_lflag & ISIG) m |= 1;
            if (t->c_lflag & ICANON) m |= 2 | ((t->c_lflag & ECHO) ? 4 : 0); /* (the console echoes only whole lines) */
            if (t->c_lflag & ICANON) m &= ~0x200u; else m |= 0x200; /* the keys as VT sequences */
            K(SetConsoleMode, o->h, m);
            break;
        }
        case 0x5413: {
            long h = in ? K(CreateFileW, L(((const W[]){'C', 'O', 'N', 'O', 'U', 'T', '$', 0})), 0xC0000000L, 3, 0, 3, 0, 0) : o->h;
            if ((int)K(GetConsoleScreenBufferInfo, h, L(s))) {
                unsigned short *z = (unsigned short *)arg;
                z[0] = (unsigned short)(s[8] - s[6] + 1); z[1] = (unsigned short)(s[7] - s[5] + 1); z[2] = z[3] = 0; r = 0;
            }
            if (in && h != BAD) K(CloseHandle, h);
            break;
        }
        case 0x540F: *(int *)arg = (int)K0(GetCurrentProcessId); r = 0; break; /* TIOCGPGRP */
        case 0x5410: case 0x5409: case 0x540A: case 0x540B: r = 0; break;
        }
    }
    __w_drop(o);
    return r;
}

/* ---- time ---- */
long __w_clock(long id, struct timespec *ts)
{
    if (id == 0 || id == 5 || id == 11) { U4 t[2]; K(GetSystemTimePreciseAsFileTime, L(t)); *ts = ft(t); return 0; }
    if (id == 2 || id == 3) {
        U4 c[2], x[2]; long k = 0, u = 0;
        if (id == 2) K(GetProcessTimes, -1, L(c), L(x), L(&k), L(&u)); else K(GetThreadTimes, -2, L(c), L(x), L(&k), L(&u));
        k += u; ts->tv_sec = k / 10000000; ts->tv_nsec = k % 10000000 * 100;
        return 0;
    }
    if (id != 1 && id != 4 && id != 6 && id != 7) return -EINVAL;
    static long f;
    long t;
    if (!f) { long g; K(QueryPerformanceFrequency, L(&g)); f = g; }
    K(QueryPerformanceCounter, L(&t));
    ts->tv_sec = t / f; ts->tv_nsec = t % f * 1000000000 / f;
    return 0;
}
long __w_ms(const struct timespec *t) { return t->tv_sec < 0 ? 0 : t->tv_sec > 2000000 ? 2000000000L : t->tv_sec * 1000 + (t->tv_nsec + 999999) / 1000000; }
long __w_sleep(const struct timespec *t)
{
    struct wth *me = ME();
    if (t->tv_sec < 0 || t->tv_nsec < 0 || t->tv_nsec > 999999999) return -EINVAL;
    if (!t->tv_sec && !t->tv_nsec) return 0;
    if (!me) { K(Sleep, __w_ms(t)); return 0; }
    /* (Sleep goes by the tick, up to 16 ms) */
    if (!me->timer) me->timer = K(CreateWaitableTimerExW, 0, 0, 2, 0x1F0003);
    long due = -(t->tv_sec > 1000000000 ? 10000000000000000L : t->tv_sec * 10000000 + (t->tv_nsec + 99) / 100);
    if (!me->timer || !(int)K(SetWaitableTimer, me->timer, L(&due), 0, 0, 0, 0)) { K(Sleep, __w_ms(t)); return 0; }
    const long r = __w_wait(&me->timer, 1, -1);
    return r == -EINTR ? r : 0;
}

/* ---- futex: within the process WaitOnAddress; in shared memory looked at again and again ---- */
static long do_futex(int *a, long op, int val, const struct timespec *t)
{
    struct wth *me = ME();
    op &= 127;
    if (op == 9) op = 0; /* FUTEX_WAIT_BITSET, all bits: the time is the clock's */
    else if (op == 10) op = 1;
    if (op == 1) {
        if (val == 1) K(WakeByAddressSingle, L(a)); else K(WakeByAddressAll, L(a));
        return 0;
    }
    if (op != 0) return -ENOSYS;
    if (__atomic_load_n(a, __ATOMIC_SEQ_CST) != val) return -EAGAIN;
    const int shared = __w_shared(a);
    long left = t ? __w_ms(t) : -1;
    if (t && left < 32) { static int fine; if (!fine) { U4 was; fine = 1; K(NtSetTimerResolution, 10000, 1, L(&was)); } }
    if (me) { me->waitaddr = a; if (__w_sig()) { me->waitaddr = 0; return -EINTR; } }
    long r = 0;
    for (;;) {
        const long k = shared ? 1 : left < 0 ? 0xffffffffL : left;
        if ((int)K(WaitOnAddress, L(a), L(&val), 4, k)) break;
        if (__w_last() != 1460) break;
        if (!shared) { r = -ETIMEDOUT; break; }
        if (__atomic_load_n(a, __ATOMIC_SEQ_CST) != val) break;
        if (left >= 0 && --left <= 0) { r = -ETIMEDOUT; break; }
        if (__w_sig()) break;
    }
    if (me) { me->waitaddr = 0; if (__w_sig()) r = -EINTR; }
    return r;
}

static long ncpu(void) { return K(GetActiveProcessorCount, 0xffff); }

/* ---- the limit of the first thread's stack: its place is reserved, the memory is there as far as the limit says ---- */
#define STACK_MAX 0x40000000L
#define STACK_MIN 0x800000L
static char *stack_hi, *stack_lo, *stack_now;
static long stack_limit(long want)
{
    if (!stack_hi) return -EINVAL;
    if (want > STACK_MAX - 2 * ZONE || want < 0) want = STACK_MAX - 2 * ZONE;
    char *lo = (char *)(L(stack_hi - want) & ~65535L);
    if (lo >= stack_now) return 0;
    U4 old;
    if (!K(VirtualAlloc, L(lo), stack_now - lo, 0x1000, 4)) return -ENOMEM;
    K(VirtualProtect, L(stack_now - ZONE), ZONE, 4, L(&old));
    stack_now = lo;
    __w_zone(lo);
    if (ME() && __w_me.hi == stack_hi) { __w_me.lo = lo; __win_set_stack(stack_hi, lo); __win_set_zone(lo - ZONE, ZONE_KEPT); }
    return 0;
}

__attribute__((noinline)) static long rename_to(const W *w, const W *w2, long flags)
{
    /* over a file that is open or may not be written, as POSIX has it (FileRenameInfoEx: replace, POSIX semantics, ignore
       the read-only attribute); else the plain way */
    struct { U4 flags, pad; long root; U4 len; W name[PATHW]; } ri = {(flags & 1) ? 2 : 0x43, 0, 0, (U4)(__w_len(w2) * 2), {0}};
    int tries = 0;
    memcpy(ri.name, w2, ri.len);
    for (;;) {
        const long h = K(CreateFileW, L(w), 0x00010000, 7, 0, 3, 0x02200000, 0);
        U4 e;
        if (h == BAD) e = __w_last();
        else {
            const int ok = (int)K(SetFileInformationByHandle, h, 22, L(&ri), sizeof ri);
            e = ok ? 0 : __w_last();
            K(CloseHandle, h);
            if (ok) return 0;
            if (e == 87 || e == 50 || e == 1) {
                const U4 ro = (flags & 1) ? 0 : (U4)K(GetFileAttributesW, L(w2)), was = ro != ~0u && (ro & 17) == 1 ? ro : 0;
                if (was) K(SetFileAttributesW, L(w2), (was & ~1u) ? was & ~1u : 0x80);
                if ((int)K(MoveFileExW, L(w), L(w2), (flags & 1) ? 0 : 1)) return 0;
                if (was) K(SetFileAttributesW, L(w2), was);
            }
        }
        const U4 a = (U4)K(GetFileAttributesW, L(w)), b = (U4)K(GetFileAttributesW, L(w2));
        if (h != BAD && a != ~0u && b != ~0u) {
            if ((a & 16) && !(b & 16)) return -ENOTDIR;
            if (!(a & 16) && (b & 16)) return -EISDIR;
            if ((a & 16) && (b & 16) && e != 32) {
                /* onto a directory: it must be empty, and goes first */
                if (!(int)K(RemoveDirectoryW, L(w2))) return __w_err();
                continue;
            }
        }
        if (!busy(e, &tries)) return __w_errno(e);
    }
}
static long unlink_at(const W *w, int dir)
{
    int tries = 0;
    for (;;) {
        const U4 at = (U4)K(GetFileAttributesW, L(w));
        if (at == ~0u) return __w_err();
        const int isdir = (at & 16) != 0, islink = (at & 0x400) != 0;
        if (dir ? !isdir : isdir && !islink) return dir ? -ENOTDIR : -EISDIR;
        if (at & 1) K(SetFileAttributesW, L(w), (at & ~1u) ? at & ~1u : 0x80);
        if ((int)(isdir ? K(RemoveDirectoryW, L(w)) : K(DeleteFileW, L(w)))) return 0;
        const U4 e = __w_last();
        if (!busy(e, &tries)) { if (at & 1) K(SetFileAttributesW, L(w), at); return __w_errno(e); }
    }
}
long __w_lock_range(struct ofd *o, long op, long off, long n)
{
    struct ov ov = {0, 0, (U4)off, (U4)((U8)off >> 32), 0};
    if (op & 8) { K(UnlockFileEx, o->h, 0, (U4)n, (U4)((U8)n >> 32), L(&ov)); return 0; }
    for (;;) {
        if ((int)K(LockFileEx, o->h, ((op & 1) ? 2 : 0) | 1, 0, (U4)n, (U4)((U8)n >> 32), L(&ov))) return 0;
        const U4 e = __w_last();
        if (e != 33 && e != 997) return __w_errno(e);
        if (!(op & 2)) return -EAGAIN;
        /* (waiting inside LockFileEx would keep every other use of the handle waiting too) */
        const struct timespec ms = {0, 2000000};
        if (__w_sleep(&ms) == -EINTR) return -EINTR;
    }
}
static long do_fcntl(long fd, long cmd, long arg)
{
    struct fdtab *t = tab();
    struct ofd *o = __w_fd(fd);
    long r = 0;
    if (!o) return -EBADF;
    switch (cmd) {
    case 0: case 1030:
        r = __w_fdput(o, (int)arg, cmd == 1030);
        if (r >= 0) return r;
        break;
    case 1: r = t->cloexec[fd]; break;
    case 2: t->cloexec[fd] = arg & 1; break;
    case 3: r = o->flags; break;
    case 4: o->flags = (o->flags & ~04000) | (int)(arg & 04000); break;
    case 5: case 6: case 7: {
        struct { short type, whence; int pad; long start, len; int pid; } *l = (void *)arg;
        long pos = 0;
        if (o->kind != F_FILE) { r = -EBADF; break; }
        if (l->whence == 1) K(SetFilePointerEx, o->h, 0, L(&pos), 1);
        if (l->whence == 2) pos = file_size(o);
        const long at = LOCKED + pos + l->start, n = l->len ? l->len : LOCKED - 1 - pos - l->start;
        if (cmd == 5) {
            if (!__w_lock_range(o, l->type == 1, at, n)) { __w_lock_range(o, 8, at, n); l->type = 2; } else l->pid = -1;
        } else {
            __w_lock_range(o, 8, at, n);
            if (l->type != 2) r = __w_lock_range(o, (l->type == 1) | (cmd == 7 ? 2 : 0), at, n);
        }
        break;
    }
    case 1031: case 1032: r = 65536; break; /* a pipe's size */
    case 8: case 9: case 10: case 11: break;
    default: r = -EINVAL;
    }
    __w_drop(o);
    return r;
}

long __w_gettid(void);
long __w_sigpending(void);
long __w_altstack(const stack_t *s, stack_t *old);
void __w_usage(long *ru);
static unsigned umask_ = 022;

/* the calls that need room for paths: apart, for a thread may have asked for a small stack */
__attribute__((noinline)) static long call_path(long n, long a, long b, long c, long d, long e, long f)
{
    W w[PATHW], w2[PATHW];
    struct ofd *o;
    long r;
    (void)f;
    switch (n) {
    case 137: if ((r = __w_name(-100, (const char *)a, w, 1))) return r; return do_statfs(w, (U8 *)b);
    case 319: { /* memfd_create: a file nobody else names, gone when closed */
        K(GetTempPathW, PATHW, L(w));
        K(GetTempFileNameW, L(w), L(((const W[]){'m', 'f', 'd', 0})), 0, L(w2));
        const long h = K(CreateFileW, L(w2), 0xC0010000L, 7, L(__w_inherit), 2, 0x04000100, 0);
        return h == BAD ? __w_err() : __w_fdnew(h, F_FILE, 2 | (b & 1 ? 02000000 : 0), __w_dup(w2));
    }
    case 258:
        if ((r = __w_name(a, (const char *)b, w, 0))) return r;
        return (int)K(CreateDirectoryW, L(w), 0) ? 0 : __w_last() == 5 && (U4)K(GetFileAttributesW, L(w)) != ~0u ? -EEXIST : __w_err();
    case 263:
        if ((r = __w_name(a, (const char *)b, w, 0))) return r;
        return unlink_at(w, (c & 0x200) != 0);
    case 264: case 316:
        if ((r = __w_name(a, (const char *)b, w, 0)) || (r = __w_name(c, (const char *)d, w2, 0))) return r;
        return rename_to(w, w2, n == 316 ? e : 0);
    case 265:
        if ((r = __w_name(a, (const char *)b, w, 0)) || (r = __w_name(c, (const char *)d, w2, 0))) return r;
        return (int)K(CreateHardLinkW, L(w2), L(w), 0) ? 0 : __w_err();
    case 266: {
        const char *t = (const char *)a;
        if ((r = __w_name(b, (const char *)c, w, 0))) return r;
        if (t[0] == '/' || (letter(t[0]) && t[1] == ':')) { if ((r = __w_path(-100, t, w2))) return r; }
        else {
            if (!K(MultiByteToWideChar, 65001, 0, a, -1, L(w2), PATHW)) return -ENAMETOOLONG;
            for (W *q = w2; *q; q++) if (*q == '/') *q = '\\';
        }
        /* (whether it is to a directory is said when it is made) */
        W full[PATHW];
        size_t k = __w_len(w);
        memcpy(full, w, (k + 1) * 2);
        if (w2[1] == ':' || w2[0] == '\\') k = 0; else while (k && full[k - 1] != '\\') k--;
        if (k + __w_len(w2) < PATHW) memcpy(full + k, w2, (__w_len(w2) + 1) * 2);
        const U4 at = (U4)K(GetFileAttributesW, L(full));
        if ((int)K(CreateSymbolicLinkW, L(w), L(w2), 2 | (at != ~0u && (at & 16) ? 1 : 0)) & 255) return 0;
        return __w_last() == 1314 ? lx_make(w, t) : __w_err();
    }
    case 267: {
        char t[PATHW * 3];
        const char *p = (const char *)b;
        if (!strncmp(p, "/proc/self/fd/", 14)) {
            if (!(o = __w_fd(last_number(p)))) return -ENOENT;
            r = o->path ? __w_utf8(o->path, t, sizeof t) : o->kind == F_CHAR ? L(strlen(strcpy(t, "/dev/tty"))) + 1 : L(strlen(strcpy(t, "pipe:"))) + 1;
            __w_drop(o);
        } else {
            if ((r = __w_name(a, p, w, 0))) return r;
            if (!strcmp(p, "/proc/self/exe")) r = __w_utf8(w, t, sizeof t);
            else if ((r = link_target(w, t, sizeof t)) >= 0) r++;
            else return (U4)K(GetFileAttributesW, L(w)) == ~0u ? -ENOENT : r;
        }
        if (r < 0) return r;
        r = r - 1 < d ? r - 1 : d;
        memcpy((char *)c, t, (size_t)r);
        return r;
    }
    case 268: case 91: { /* chmod: whether it may be written is all there is */
        if (n == 91) { if (!(o = __w_fd(a))) return -EBADF; if (o->path) memcpy(w, o->path, (__w_len(o->path) + 1) * 2); else w[0] = 0; __w_drop(o); if (!w[0]) return 0; c = b; }
        else if ((r = __w_name(a, (const char *)b, w, 1))) return r;
        const U4 at = (U4)K(GetFileAttributesW, L(w));
        if (at == ~0u) return __w_err();
        const U4 want = (c & 0200) || (at & 16) ? at & ~1u : at | 1;
        if (want != at) K(SetFileAttributesW, L(w), want ? want : 0x80);
        return 0;
    }
    case 260: if ((r = __w_name(a, (const char *)b, w, 1))) return r; return (U4)K(GetFileAttributesW, L(w)) == ~0u ? __w_err() : 0;
    case 79:
        if (!K(GetCurrentDirectoryW, PATHW, L(w))) return __w_err();
        r = __w_utf8(w, (char *)a, b);
        return r;
    case 80: case 81:
        if (n == 81) {
            if (!(o = __w_fd(a))) return -EBADF;
            r = o->kind == F_DIR ? 0 : -ENOTDIR;
            if (!r) memcpy(w, o->path, (__w_len(o->path) + 1) * 2);
            __w_drop(o);
            if (r) return r;
        } else if ((r = __w_name(-100, (const char *)a, w, 1))) return r;
        if (__w_me.vf) { /* (a vfork child's own: only its program starts there) */
            const U4 at = (U4)K(GetFileAttributesW, L(w));
            if (at == ~0u || !(at & 16)) return at == ~0u ? -ENOENT : -ENOTDIR;
            memcpy(__w_me.vf->cwd, w, sizeof w); __w_me.vf->cwd_set = 1;
            return 0;
        }
        return (int)K(SetCurrentDirectoryW, L(w)) ? 0 : __w_err();
    case 63: {
        static const char *const s[6] = {"Windows", "", "10.0", "mcc", "x86_64", ""};
        for (int i = 0; i < 6; i++) strcpy((char *)a + 65 * i, s[i]);
        U4 k = PATHW;
        if ((int)K(GetComputerNameExW, 1, L(w), L(&k))) __w_utf8(w, (char *)a + 65, 65);
        return 0;
    }
    case 157:
        if (a == 15) {
            strncpy(__w_me.name, (const char *)b, 15);
            K(MultiByteToWideChar, 65001, 0, L(__w_me.name), -1, L(w), 32);
            K(SetThreadDescription, -2, L(w));
        } else if (a == 16) strcpy((char *)b, __w_me.name);
        else if (a == 1 && !__w_me.vf) return __w_pdeathsig(b, __syscall(110, 0, 0, 0, 0, 0, 0));
        return 0;
    case 133: case 259: { /* mknod, mknodat: a FIFO or a file */
        if (n == 133) { c = b; b = a; a = -100; }
        if ((r = __w_name(a, (const char *)b, w, 0))) return r;
        if ((c & S_IFMT) == S_IFIFO) return fifo_make(w);
        if ((c & S_IFMT) && (c & S_IFMT) != S_IFREG) return -EPERM;
        r = __syscall(257, a, b, 0301, c & 07777, 0, 0);
        return r < 0 ? r : __w_close(r);
    }
    default: return -ENOSYS;
    }
}
static long call(long n, long a, long b, long c, long d, long e, long f)
{
    struct ofd *o;
    long r;
    switch (n) {
    case 0: return do_rw(a, 0, (char *)b, c, 0, 0);
    case 1: return do_rw(a, 1, (char *)b, c, 0, 0);
    case 17: return do_rw(a, 0, (char *)b, c, d, 1);
    case 18: return do_rw(a, 1, (char *)b, c, d, 1);
    case 19: return do_rwv(a, 0, (void *)b, c, 0, 0);
    case 20: return do_rwv(a, 1, (void *)b, c, 0, 0);
    case 295: return do_rwv(a, 0, (void *)b, c, d, 1);
    case 296: return do_rwv(a, 1, (void *)b, c, d, 1);
    case 40: return copy_fd(b, (long *)c, a, 0, d);
    case 326: return copy_fd(a, (long *)b, c, (long *)d, e);
    case 257: return do_open(a, (const char *)b, c, d & ~(long)umask_);
    case 3: return __w_close(a);
    case 436: for (long i = a; i <= b && i < NFD; i++) __w_close(i); return 0;
    case 8:
        if (!(o = __w_fd(a))) return -EBADF;
        r = -ESPIPE;
        if (o->kind == F_DIR) {
            __lock(&o->lock);
            if (o->find) K(FindClose, o->find);
            o->find = 0; o->eof = 0; o->pos = r = b;
            __unlock(&o->lock);
        } else if (o->kind == F_FILE) {
            r = 0;
            if (c == 3 || c == 4) { /* SEEK_DATA, SEEK_HOLE: a file without holes */
                const long z = file_size(o);
                if (b >= z) { r = -ENXIO; goto seek; }
                if (c == 4) b = z;
                c = 0;
            }
            if (c < 0 || c > 2 || !(int)K(SetFilePointerEx, o->h, b, L(&r), c)) r = -EINVAL;
        seek:;
        } else if (o->kind == F_MEM) {
            r = b + (c == 1 ? o->mem->pos : c == 2 ? o->mem->len : 0);
            if (r < 0 || c > 2) r = -EINVAL; else o->mem->pos = r;
        } else if (o->kind == F_DEV) r = 0;
        __w_drop(o);
        return r;
    case 5: return do_fstat(a, (struct stat *)b);
    case 262: return (d & 0x1000) && !*(const char *)b ? do_fstat(a, (struct stat *)c) : do_stat(a, (const char *)b, (struct stat *)c, (d & 0x100) != 0);
    case 217: return do_getdents(a, (char *)b, c);
    case 138:
        if (!(o = __w_fd(a))) return -EBADF;
        r = o->path ? do_statfs(o->path, (U8 *)b) : -ENOSYS;
        __w_drop(o);
        return r;
    case 9: return __w_mmap(a, b, c, d, e, f);
    case 10: return __w_mprotect((char *)a, b, c);
    case 11: return __w_munmap((char *)a, b);
    case 25: return __w_mremap(a, b, c, d);
    case 26: K(FlushViewOfFile, a, b); return 0;
    case 27: memset((void *)c, 1, (size_t)((b + 4095) >> 12)); return 0;
    case 28: return __w_madvise((char *)a, b, c);
    case 221: case 187: return 0; /* fadvise64, readahead */
    case 149: case 150: case 151: case 152: return 0; /* mlock, munlock */
    case 12: return 0; /* brk */
    case 32: case 292: case 33:
        if (!(o = __w_fd(a))) return -EBADF; /* (its reference is the new number's) */
        if (n == 32) { r = __w_fdput(o, 0, 0); if (r < 0) __w_drop(o); return r; }
        if (b < 0 || b >= NFD || (n == 292 && a == b)) { __w_drop(o); return b < 0 || b >= NFD ? -EBADF : -EINVAL; }
        { struct fdtab *t = tab();
          __lock(&__w_fdlock); struct ofd *old = t->o[b]; t->o[b] = o; t->cloexec[b] = n == 292 && (c & 02000000); if (b >= t->top) t->top = (int)b + 1; __unlock(&__w_fdlock);
          if (old) __w_drop(old); }
        return b;
    case 72: return do_fcntl(a, b, c);
    case 16: return do_ioctl(a, b, c);
    case 293: {
        long h[2], fa, fb;
        if (!(int)K(CreatePipe, L(&h[0]), L(&h[1]), L(__w_inherit), 65536)) return __w_err();
        if ((fa = __w_fdnew(h[0], F_PIPE, (int)b & 02004000, 0)) < 0) { K(CloseHandle, h[1]); return fa; }
        if ((fb = __w_fdnew(h[1], F_PIPE, 1 | ((int)b & 02004000), 0)) < 0) { __w_close(fa); return fb; }
        ((int *)a)[0] = (int)fa; ((int *)a)[1] = (int)fb;
        return 0;
    }
    case 74: case 75: case 277: case 306:
        if (!(o = __w_fd(a))) return -EBADF;
        r = o->kind == F_PIPE || o->kind == F_SOCK || o->kind == F_FIFO ? -EINVAL : 0;
        if (o->kind == F_FILE && (o->flags & 3)) r = (int)K(FlushFileBuffers, o->h) ? 0 : __w_err();
        __w_drop(o);
        return r;
    case 162: return 0; /* sync */
    case 76:
        if ((r = do_open(-100, (const char *)a, 1, 0)) < 0) return r;
        b = __syscall(77, r, b, 0, 0, 0, 0);
        __w_close(r);
        return b;
    case 77: case 285: {
        if (n == 285 && b) return -EOPNOTSUPP;
        if (!(o = __w_fd(a))) return -EBADF;
        long sz = n == 77 ? b : c + d;
        if (o->kind != F_FILE || !(o->flags & 3) || sz < 0) r = o->kind != F_FILE || sz < 0 ? -EINVAL : n == 77 ? -EINVAL : -EBADF;
        else if (n == 285 && file_size(o) >= sz) r = 0; /* (fallocate: the size alone) */
        else r = (int)K(SetFileInformationByHandle, (o->flags & 02000) ? par_handle(o) : o->h, 6 /* FileEndOfFileInfo */, L(&sz), 8) ? 0 : __w_err();
        __w_drop(o);
        return r;
    }
    case 73: /* flock */
        if (!(o = __w_fd(a))) return -EBADF;
        r = o->kind == F_FILE ? __w_flock(o, b) : 0;
        __w_drop(o);
        return r;
    case 269: case 439: {
        struct stat st;
        if (!strcmp((const char *)b, "/dev/null")) return 0;
        if ((r = do_stat(a, (const char *)b, &st, 0))) return r;
        return (c & 2) && !S_ISDIR(st.st_mode) && !(st.st_mode & 0200) ? -EACCES : 0;
    }
    case 93: return 0;
    case 95: r = umask_; umask_ = (unsigned)a & 0777; return r;
    case 280: return do_utimens(a, (const char *)b, (const struct timespec *)c, d & 0x100);
    case 228: return __w_clock(a, (struct timespec *)b);
    case 229: if (b) { ((struct timespec *)b)->tv_sec = 0; ((struct timespec *)b)->tv_nsec = 100; } return 0;
    case 35: case 230: {
        struct timespec now, t = *(const struct timespec *)(n == 35 ? a : c);
        struct timespec *left = (struct timespec *)(n == 35 ? b : d);
        __w_clock(n == 230 && a != 1 ? a : 1, &now);
        if (n == 230 && (b & 1)) {
            t.tv_sec -= now.tv_sec; t.tv_nsec -= now.tv_nsec;
            if (t.tv_nsec < 0) t.tv_nsec += 1000000000, t.tv_sec--;
            if (t.tv_sec < 0) return 0;
            left = 0;
        }
        r = __w_sleep(&t);
        if (r == -EINTR && left) {
            struct timespec x;
            __w_clock(1, &x);
            long ns = (t.tv_sec - (x.tv_sec - now.tv_sec)) * 1000000000 + t.tv_nsec - (x.tv_nsec - now.tv_nsec);
            if (ns < 0) ns = 0;
            left->tv_sec = ns / 1000000000; left->tv_nsec = ns % 1000000000;
        }
        return r;
    }
    case 24: K0(SwitchToThread); return 0;
    case 39: return K0(GetCurrentProcessId);
    case 110: {
        struct { long st; void *peb; long aff, pri; long pid, parent; } i = {0};
        U4 got;
        K(NtQueryInformationProcess, -1, 0, L(&i), 48, L(&got));
        return i.parent ? i.parent : 1;
    }
    case 186: return __w_gettid();
    case 218: __w_thread_enter(0); __w_me.clear = (int *)a; return __w_gettid();
    case 202: return do_futex((int *)a, b, (int)c, (const struct timespec *)d);
    case 60: __w_thread_end(0, 0);
    case 231: __w_exit((int)a);
    case 56: return (a & 0x4000) ? -ENOSYS : __w_fork();
    case 59: return __w_exec((const char *)a, (char **)b, (char **)c);
    case 61: return __w_waitpid(a, (int *)b, c, (long *)d);
    case 247: { /* waitid */
        int st = 0;
        if (a == 2) b = -1;
        r = __w_waitpid(a == 0 ? -1 : b, &st, c, (long *)e);
        if (r < 0) return r;
        if (d) {
            siginfo_t *si = (siginfo_t *)d;
            memset(si, 0, sizeof *si);
            if (r) { si->si_signo = SIGCHLD; si->si_pid = (int)r; si->si_code = (st & 127) ? 2 : 1; si->si_status = (st & 127) ? st & 127 : st >> 8; }
        }
        return 0;
    }
    case 204: {
        const long k = ncpu();
        U8 pa = 0, sa = 0;
        if (b < 8) return -EINVAL;
        memset((void *)c, 0, (size_t)b);
        for (long i = 0; i < k && i < b * 8; i++) ((unsigned char *)c)[i >> 3] |= (unsigned char)(1 << (i & 7));
        if (k <= 64 && (int)K(GetProcessAffinityMask, -1, L(&pa), L(&sa)) && pa) {
            if (ME() && (a == 0 || a == __w_gettid())) { /* the thread's own: known by setting it */
                const U8 was = (U8)K(SetThreadAffinityMask, -2, pa);
                if (was) { K(SetThreadAffinityMask, -2, was); pa = was; }
            }
            *(U8 *)c = pa;
        }
        return b < 128 ? b & ~7L : 128;
    }
    case 203: {
        U8 m = b >= 8 ? *(const U8 *)c : 0, pa = 0, sa = 0;
        K(GetProcessAffinityMask, -1, L(&pa), L(&sa));
        if (!(m & sa)) return -EINVAL;
        if (a == 0 || a == __w_gettid()) return K(SetThreadAffinityMask, -2, m & sa) ? 0 : __w_err();
        const long h = K(OpenThread, 0x60, 0, a);
        if (!h) return -ESRCH;
        r = K(SetThreadAffinityMask, h, m & sa) ? 0 : __w_err();
        K(CloseHandle, h);
        return r;
    }
    case 309: if (a) *(int *)a = (int)K0(GetCurrentProcessorNumber); if (b) *(int *)b = 0; return 0;
    case 318: KD("bcryptprimitives.dll", ProcessPrng, a, b); return b;
    case 99: { /* sysinfo */
        struct { U4 len, load; U8 total, avail, x[5]; } m = {.len = 64};
        K(GlobalMemoryStatusEx, L(&m));
        U8 *s = (U8 *)a;
        memset(s, 0, 112);
        s[0] = (U8)K0(GetTickCount64) / 1000; s[4] = m.total; s[5] = m.avail; *(U4 *)((char *)a + 104) = 1;
        return 0;
    }
    case 98:
        memset((void *)b, 0, 144);
        if (!a) __w_usage((long *)b);
        else if (a == 1) { struct timespec t; __w_clock(3, &t); *(long *)b = t.tv_sec; ((long *)b)[1] = t.tv_nsec / 1000; }
        return 0;
    case 100: {
        U8 t[4];
        K(GetProcessTimes, -1, L(&t[0]), L(&t[1]), L(&t[2]), L(&t[3]));
        if (a) { ((long *)a)[0] = L(t[3] / 100000); ((long *)a)[1] = L(t[2] / 100000); ((long *)a)[2] = ((long *)a)[3] = 0; }
        return K0(GetTickCount64) / 10;
    }
    case 302: /* prlimit64: the stack's is real, the rest are figures */
        if (c && b == 3 && (r = stack_limit(*(const long *)c)) < 0) return r;
        if (d) {
            U8 *l = (U8 *)d;
            l[0] = l[1] = ~0ul;
            if (b == 3) l[0] = (U8)(stack_hi - stack_now), l[1] = STACK_MAX - 2 * ZONE;
            if (b == 7) l[0] = l[1] = NFD;
        }
        return 0;
    case 102: case 104: case 107: case 108: return 1000;
    case 115: if (a > 0) *(U4 *)b = 1000; return 1;
    case 118: case 120: for (int i = 0; i < 3; i++) *(U4 *)(i == 0 ? a : i == 1 ? b : c) = 1000; return 0;
    case 105: case 106: case 113: case 114: case 117: case 119: return 0;
    case 109: return 0;
    case 111: case 121: case 124: return a ? a : K0(GetCurrentProcessId);
    case 112: return K0(GetCurrentProcessId);
    case 140: { const long p = K(GetPriorityClass, -1); return p == 0x40 ? 1 : p == 0x4000 ? 10 : p == 0x8000 ? 25 : p == 0x80 ? 33 : 20; }
    case 141: K(SetPriorityClass, -1, c >= 15 ? 0x40 : c >= 5 ? 0x4000 : c <= -15 ? 0x80 : c <= -5 ? 0x8000 : 0x20); return 0;
    case 13: return __w_sigaction(a, (const struct sigaction *)b, (struct sigaction *)c);
    case 14: return __w_sigmask(a, (const unsigned long *)b, (unsigned long *)c);
    case 127: *(unsigned long *)a = (unsigned long)__w_sigpending(); return 0;
    case 128: return __w_sigwait(*(const unsigned long *)a, (siginfo_t *)b, (const struct timespec *)c);
    case 130: return __w_sigsuspend(*(const unsigned long *)a);
    case 131: return __w_altstack((const stack_t *)a, (stack_t *)b);
    case 36: return __w_itimer(a, 0, (long *)b);
    case 38: return __w_itimer(a, (const long *)b, (long *)c);
    case 62: return __w_kill(a, b);
    case 200: return __w_tkill(a, b);
    case 234: return __w_tkill(b, c);
    case 7: return __w_poll((void *)a, b, c);
    case 271: { const struct timespec *t = (const void *)c; return __w_poll((void *)a, b, t ? __w_ms(t) : -1); }
    case 270: { const struct timespec *t = (const void *)e; return __w_select(a, (unsigned long *)b, (unsigned long *)c, (unsigned long *)d, t ? __w_ms(t) : -1); }
    case 41: case 42: case 43: case 44: case 45: case 46: case 47: case 48: case 49: case 50: case 51: case 52: case 53: case 54: case 55: case 288:
        return __w_net(n, a, b, c, d, e, f);
    default: return call_path(n, a, b, c, d, e, f);
    }
}

long __syscall(long n, long a, long b, long c, long d, long e, long f)
{
    struct wth *t = ME();
    long r;
    if (!t) return call(n, a, b, c, d, e, f);
    do {
        t->insys++;
        r = call(n, a, b, c, d, e, f);
        t->insys--;
        if (t->restore || __w_sig()) r = __w_run_signals(r, n);
    } while (r == -512); /* the handlers wanted the call restarted */
    return r;
}

void __set_tp(void *tp)
{
    char *fs = (char *)tp + __tls.bias + __tls.memsz - __TCB_SIZE;
    *(char **)fs = fs;
    __win_set_fs(fs);
    __w_me.lo = stack_now; __w_me.hi = stack_hi;
    __w_thread_enter(0);
}

/* ---- the start ---- */
/* the TEB slot the compiler's code reads: TlsAlloc until it gives number 63, then the others back */
void __w_take_slot(void)
{
    U4 got[64], ng = 0, t;
    while ((t = (U4)K0(TlsAlloc)) < 63 && ng < 64) got[ng++] = t;
    if (t != 63) missing(mods[0], "(TLS slot 63 is taken)");
    while (ng) K(TlsFree, got[--ng]);

    /* Windows runs a program without a window in front at the lower clock it calls efficient (measured: integer
       arithmetic 2.4 s, 1.2 s with this), unless the program says that it is not to: ProcessPowerThrottling, no
       throttling of the execution speed. */
    { const U4 speed[3] = {1, 1, 0}; K(SetProcessInformation, -1, 4, L(speed), sizeof speed); }
}

/* an argument that names a file the way Windows' shells write it: the program looks for slashes */
static void to_slashes(char *s)
{
    char *b = strrchr(s, '\\');
    W w[PATHW];
    if (!b || s[0] == '-' || strpbrk(s, "\"*?<>|\n")) return;
    if (!(letter(s[0]) && s[1] == ':' && s[2] == '\\') && !(s[0] == '.' && (s[1] == '\\' || (s[1] == '.' && s[2] == '\\')))) {
        /* else only if it is there, or its directory is */
        if (strlen(s) >= PATHW) return;
        K(MultiByteToWideChar, 65001, 0, L(s), -1, L(w), PATHW);
        if ((U4)K(GetFileAttributesW, L(w)) == ~0u) {
            size_t k = __w_len(w);
            while (k && w[k - 1] != '\\') k--;
            if (k < 2) return;
            w[k - 1] = 0;
            const U4 at = (U4)K(GetFileAttributesW, L(w));
            if (at == ~0u || !(at & 16)) return;
        }
    }
    for (; *s; s++) if (*s == '\\') *s = '/';
}

U8 __w_line_exact;
U8 __w_line_sum(const W *cl)
{
    U8 h = 0xcbf29ce484222325;
    for (; *cl; cl++) h = (h ^ *cl) * 0x100000001b3;
    return h | 1;
}
/* the command line taken apart as Microsoft's C run time does; the words, in UTF-8 */
static long split_args(const W *cl, char **argv, long max)
{
    const size_t cn = __w_len(cl);
    W *wb = __w_alloc((cn + 2) * 2);
    char *ab = __w_alloc(3 * cn + 8);
    long argc = 0;
    for (const W *q = cl; ; ) {
        while (*q == ' ' || *q == '\t') q++;
        if (!*q) break;
        size_t k = 0;
        int in = 0;
        while (*q && (in || (*q != ' ' && *q != '\t'))) {
            size_t bs = 0;
            while (argc && *q == '\\') bs++, q++;
            if (*q == '"') {
                for (size_t i = 0; i < bs / 2; i++) wb[k++] = '\\';
                if (bs & 1) wb[k++] = '"', q++;
                else if (in && q[1] == '"') wb[k++] = '"', q += 2;
                else in = !in, q++;
            } else {
                for (size_t i = 0; i < bs; i++) wb[k++] = '\\';
                if (!bs) wb[k++] = *q++;
            }
        }
        wb[k] = 0;
        if (argc < max) argv[argc++] = ab;
        ab += K(WideCharToMultiByte, 65001, 0, L(wb), -1, L(ab), L(3 * k + 1), 0, 0);
    }
    __w_free(wb);
    return argc;
}
/* PATH as this library's programs read it: "C:\a;D:\b" is /mnt/c/a:/mnt/d/b */
static char *path_in(const char *v)
{
    char *s = __w_alloc(strlen(v) * 2 + 1024), *o = s;
    memcpy(o, "PATH=", 5); o += 5;
    if (v[0] == '/' && !strchr(v, ';')) { strcpy(o, v); return s; }
    while (*v) {
        const char *e = v + strcspn(v, ";");
        if (e > v) {
            if (o != s + 5) *o++ = ':';
            if (*v == '"') v++;
            if (letter(v[0]) && v[1] == ':') { memcpy(o, "/mnt/", 5); o[5] = (char)(v[0] | 32); o += 6; v += 2; }
            for (; v < e; v++) if (*v != '"') *o++ = *v == '\\' ? '/' : *v;
            while (o[-1] == '/' && o - s > 6) o--;
        }
        v = *e ? e + 1 : e;
    }
    *o = 0;
    return s;
}
char **__w_argv;
char *__w_given_args;
long __w_given_nargs;
void __w_start_fds(const unsigned char *blob, long nblob);

static void start2(void *sp) { __libc_start(sp); }
static void start1(void *p)
{
    (void)p;
    static long *sp;
    const W *ev = (const W *)K0(GetEnvironmentStringsW);
    long argc = 0, nenv = 0, nsp;
    for (const W *q = ev; *q; q += __w_len(q) + 1) nenv++;
    const W *cl = (const W *)K0(GetCommandLineW);
    const long max = __w_given_args ? __w_given_nargs : L(__w_len(cl)) / 2 + 2;
    sp = __w_alloc((size_t)(max + nenv + 32) * 8);
    if (__w_given_args) {
        char *s = __w_given_args;
        for (; argc < max; argc++) { sp[1 + argc] = L(s); s += strlen(s) + 1; }
    } else argc = split_args(cl, (char **)sp + 1, max);
    if (argc) { /* (the name a program goes by, which many look at, is without .exe) */
        char *s = (char *)sp[1];
        for (; *s; s++) if (*s == '\\') *s = '/';
        if (s - (char *)sp[1] > 4 && s[-4] == '.' && (s[-3] | 32) == 'e' && (s[-2] | 32) == 'x' && (s[-1] | 32) == 'e' && s[-5] != '/') s[-4] = 0;
    }
    /* (not what a program of ours passed: its arguments arrive as they are. cmd.exe hands on what it was started with to
       what it starts, so the line must be the one that was meant) */
    if (!__w_given_args && __w_line_exact != __w_line_sum(cl)) for (long i = 2; i <= argc; i++) to_slashes((char *)sp[i]);
    __w_argv = (char **)sp + 1;
    sp[0] = argc;
    nsp = argc + 2;
    int home = 0;
    const char *prof = 0;
    for (; *ev; ev += __w_len(ev) + 1) {
        const size_t k = __w_len(ev);
        if (*ev == '=') continue;
        char *s = __w_alloc(3 * k + 1);
        K(WideCharToMultiByte, 65001, 0, L(ev), -1, L(s), L(3 * k + 1), 0, 0);
        if (!strncmp(s, "Path=", 5) || !strncmp(s, "PATH=", 5)) s = path_in(s + 5);
        if (!strncmp(s, "HOME=", 5)) { home = 1; for (char *q = s; *q; q++) if (*q == '\\') *q = '/'; }
        if (!strncmp(s, "TMPDIR=", 7)) for (char *q = s; *q; q++) if (*q == '\\') *q = '/';
        if (!strncmp(s, "USERPROFILE=", 12)) prof = s + 12;
        sp[nsp++] = L(s);
    }
    if (!home && prof) { /* HOME: the user's directory */
        char *s = __w_alloc(strlen(prof) + 6);
        memcpy(s, "HOME=", 5);
        strcpy(s + 5, prof);
        for (char *q = s; *q; q++) if (*q == '\\') *q = '/';
        sp[nsp++] = L(s);
    }
    nsp++;
    /* what the kernel would say beside the environment: the program headers, the page size */
    const long ph = L(__ehdr_start) + *(const long *)(__ehdr_start + 32);
    const long aux[] = {3, ph, 4, 56, 5, *(const unsigned short *)(__ehdr_start + 56), 6, 4096, 0, 0};
    memcpy(sp + nsp, aux, sizeof aux);
    /* the first thread's stack: in the arena, for fork (Windows' own is another one in every process) */
    start2(sp);
}
void __win_start(void)
{
    struct { U4 cb, p0; void *res, *desk, *title; U4 pos[7], flags; unsigned short show, nblob; U4 p1; const unsigned char *blob; long std[3]; } si = {.cb = 104};
    U4 m;
    K(GetStartupInfoW, L(&si));
    if (si.nblob == 32 && !memcmp(si.blob + 8, "MCCFORK1", 8)) __w_fork_child(si.blob);
    __w_take_slot();
    __w_sig_init();
    __w_start_fds(si.blob, si.blob ? si.nblob : 0);
    for (int i = 0; i < 3; i++)
        if (__w_fds.o[i] && __w_fds.o[i]->kind == F_CHAR && (int)K(GetConsoleMode, __w_fds.o[i]->h, L(&m))) {
            K(SetConsoleOutputCP, 65001);
            if (i) K(SetConsoleMode, __w_fds.o[i]->h, m | 5); else K(SetConsoleCP, 65001); /* escape sequences */
        }
    const long s = __w_mmap(0, STACK_MAX, 0, 0x22, -1, 0);
    if (s < 0 && s > -4096) K(ExitProcess, 127);
    stack_hi = (char *)s + STACK_MAX;
    stack_now = stack_hi - STACK_MIN;
    stack_lo = (char *)s;
    if (!K(VirtualAlloc, L(stack_now), STACK_MIN, 0x1000, 4)) K(ExitProcess, 127);
    __w_zone(stack_now);
    __win_set_zone(stack_now - ZONE, ZONE_KEPT);
    __win_switch(stack_hi, stack_now, start1, 0);
}

void __restore_rt(void) { __builtin_trap(); } /* (named in sigaction; the frames here return their own way) */

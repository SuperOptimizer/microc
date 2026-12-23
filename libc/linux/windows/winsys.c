/* winsys.c - the system calls of x86-64 Linux that this library makes, on Windows' kernel32 (and WaitOnAddress).
   Everything above __syscall is the Linux library unchanged. A program is one image at a fixed address (mcc's pe.c);
   the loader fills in __win_iat, and every other entry point is found by name. Text is UTF-8, paths may use either
   slash and a drive ("C:/x"); /tmp is %TEMP%, /dev/null NUL, /mnt/c/x C:\x. There is no fork (ENOSYS). */
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include "../src/thread.h"
#undef __syscall

typedef unsigned short W;
typedef uint32_t U4;
typedef uint64_t U8;
long __wincall(void *fn, long n, const long *args);
void __win_thread_entry(void);
void __win_set_fs(void *fs);
void __libc_start(long *sp);
long __win_map_fixed(char *a, long n, long h, long off, long prot); /* windll.c */
extern const char __ehdr_start[];

void *__win_iat[3] = {(void *)1, 0, 0}; /* GetProcAddress, LoadLibraryA (in .data: the loader writes them) */

static void *dll(const char *name) { return (void *)__wincall(__win_iat[1], 1, (long[]){(long)name}); }
void *__win_sym(const char *name)
{
    static void *mods[3];
    static const char *const names[3] = {"kernel32.dll", "kernelbase.dll", "ntdll.dll"};
    for (int i = 0; i < 3; i++) {
        if (!mods[i]) mods[i] = dll(names[i]);
        void *p = (void *)__wincall(__win_iat[0], 2, (long[]){(long)mods[i], (long)name});
        if (p) return p;
    }
    static const char msg[] = "libc: a Windows entry point is missing: ";
    U4 did;
    void *w = (void *)__wincall(__win_iat[0], 2, (long[]){(long)mods[0], (long)"WriteFile"});
    void *g = (void *)__wincall(__win_iat[0], 2, (long[]){(long)mods[0], (long)"GetStdHandle"});
    const long h = __wincall(g, 1, (long[]){-12});
    __wincall(w, 5, (long[]){h, (long)msg, sizeof msg - 1, (long)&did, 0});
    __wincall(w, 5, (long[]){h, (long)name, (long)strlen(name), (long)&did, 0});
    __builtin_trap();
}
#define K(name, ...) __extension__({ static void *p_; if (!p_) p_ = __win_sym(#name); \
    const long a_[] = {__VA_ARGS__}; __wincall(p_, (long)(sizeof a_ / sizeof *a_), a_); })
#define K0(name) K(name, 0)
#define L(x) ((long)(x))
#define BAD ((long)-1)

static long werr(void)
{
    switch ((U4)K0(GetLastError)) {
    case 2: case 3: case 53: case 67: case 123: case 126: case 161: return -ENOENT;
    case 4: return -EMFILE;
    case 5: case 19: case 32: case 33: return -EACCES;
    case 6: return -EBADF;
    case 8: case 14: case 1455: return -ENOMEM;
    case 17: return -EXDEV;
    case 38: return 0;
    case 39: case 112: return -ENOSPC;
    case 50: case 120: return -ENOSYS;
    case 80: case 183: return -EEXIST;
    case 87: case 131: return -EINVAL;
    case 109: case 232: case 233: return -EPIPE;
    case 145: return -ENOTEMPTY;
    case 206: return -ENAMETOOLONG;
    case 267: return -ENOTDIR;
    default: return -EIO;
    }
}

/* ---- descriptors: a number names an open file, which has the position (dup shares it) ---- */
enum { F_FILE, F_CHAR, F_PIPE, F_DIR };
struct ofd { long h; volatile int refs, lock; int kind, flags, eof, first; long pos; long find; W *path; };
#define NFD 8192
static struct ofd *fds[NFD];
static volatile int fd_lock;
static struct ofd std[3];

static void *halloc(size_t n)
{
    static long heap;
    if (!heap) heap = K0(GetProcessHeap);
    return (void *)K(HeapAlloc, heap, 8, L(n));
}
static void hfree(void *p) { if (p) K(HeapFree, K0(GetProcessHeap), 0, L(p)); }

static int fd_put(struct ofd *o, int from)
{
    __lock(&fd_lock);
    for (int i = from; i < NFD; i++)
        if (!fds[i]) { fds[i] = o; __unlock(&fd_lock); return i; }
    __unlock(&fd_lock);
    return -EMFILE;
}
static struct ofd *fd_get(long fd)
{
    struct ofd *o = 0;
    if (fd < 0 || fd >= NFD) return 0;
    __lock(&fd_lock);
    if ((o = fds[fd])) __atomic_fetch_add(&o->refs, 1, __ATOMIC_SEQ_CST);
    __unlock(&fd_lock);
    return o;
}
static void ofd_drop(struct ofd *o)
{
    if (__atomic_fetch_sub(&o->refs, 1, __ATOMIC_SEQ_CST) != 1) return;
    if (o->find) K(FindClose, o->find);
    if (o->h && o->h != BAD) K(CloseHandle, o->h);
    hfree(o->path);
    if (o < std || o >= std + 3) hfree(o);
}
static long fd_new(long h, int kind, int flags, W *path)
{
    struct ofd *o = halloc(sizeof *o);
    if (!o) return -ENOMEM;
    o->h = h; o->kind = kind; o->flags = flags; o->path = path; o->refs = 1;
    const int fd = fd_put(o, 0);
    if (fd < 0) ofd_drop(o);
    return fd;
}

/* ---- paths ---- */
#define PATHW 2048
static size_t wlen(const W *s) { size_t n = 0; while (s[n]) n++; return n; }
static long wpath(long dir, const char *p, W *out)
{
    W t[PATHW];
    int n = 0;
    if (!p) return -EFAULT;
    if (!*p) return -ENOENT;
    if (!strcmp(p, "/dev/null")) { memcpy(out, (const W[]){'\\', '\\', '.', '\\', 'N', 'U', 'L', 0}, 16); return 0; }
    if (!strncmp(p, "/tmp", 4) && (!p[4] || p[4] == '/')) {
        n = (int)K(GetTempPathW, PATHW, L(t));
        p += p[4] ? 5 : 4;
    } else if (!strncmp(p, "/mnt/", 5) && p[5] && (!p[6] || p[6] == '/')) {
        t[0] = (W)p[5]; t[1] = ':'; t[2] = '\\'; n = 3;
        p += p[6] ? 7 : 6;
    } else if (dir != -100 && p[0] != '/' && p[0] != '\\' && !(p[0] && p[1] == ':')) {
        struct ofd *o = fd_get(dir);
        if (!o) return -EBADF;
        if (o->kind != F_DIR) { ofd_drop(o); return -ENOTDIR; }
        n = (int)wlen(o->path);
        memcpy(t, o->path, (size_t)n * 2);
        t[n++] = '\\';
        ofd_drop(o);
    }
    if (*p) {
        const long m = K(MultiByteToWideChar, 65001, 0, L(p), -1, L(t + n), PATHW - n);
        if (!m) return -ENAMETOOLONG;
    } else t[n] = 0;
    for (W *q = t; *q; q++) if (*q == '/') *q = '\\';
    const long m = K(GetFullPathNameW, L(t), PATHW - 8, L(out), 0);
    if (!m) return werr();
    if (m >= PATHW - 8) return -ENAMETOOLONG;
    if (m >= 240 && out[1] == ':') {
        memmove(out + 4, out, (size_t)(m + 1) * 2);
        out[0] = out[1] = out[3] = '\\'; out[2] = '?';
    }
    return 0;
}
static W *wdup(const W *s) { const size_t n = (wlen(s) + 1) * 2; W *d = halloc(n); if (d) memcpy(d, s, n); return d; }
static long to_utf8(const W *s, char *out, long cap)
{
    if (s[0] == '\\' && s[1] == '\\' && s[2] == '?') s += 4;
    const long n = K(WideCharToMultiByte, 65001, 0, L(s), -1, L(out), cap, 0, 0);
    if (!n) return -ERANGE;
    for (char *q = out; *q; q++) if (*q == '\\') *q = '/';
    return n; /* with the 0 */
}

static long do_open(long dir, const char *path, long fl, long mode)
{
    W w[PATHW];
    const long e = wpath(dir, path, w);
    if (e) return e;
    const U4 at = (U4)K(GetFileAttributesW, L(w));
    const int isdir = at != ~0u && (at & 16);
    if ((fl & 0200000) && at != ~0u && !isdir) return -ENOTDIR;
    if (isdir) {
        if ((fl & 3) || (fl & 0100)) return -EISDIR;
        return fd_new(0, F_DIR, (int)fl, wdup(w));
    }
    const int acc = (int)(fl & 3);
    const long access = acc == 0 ? 0x80000000L : acc == 1 ? 0x40000000L : 0xc0000000L;
    const long disp = (fl & 0300) == 0300 ? 1 : (fl & 0100) ? ((fl & 01000) ? 2 : 4) : (fl & 01000) ? 5 : 3;
    const long h = K(CreateFileW, L(w), access, 7, 0, disp, (fl & 0100) && !(mode & 0200) ? 1 : 0x80, 0);
    if (h == BAD) return werr();
    const long type = K(GetFileType, h);
    return fd_new(h, type == 1 ? F_FILE : type == 3 ? F_PIPE : F_CHAR, (int)fl, wdup(w));
}

/* ---- reading and writing: files at a position of our own ---- */
struct ov { long a, b; U4 lo, hi; long ev; };
static long rw(struct ofd *o, int wr, char *buf, long n, long pos)
{
    long done = 0;
    while (done < n) {
        const long k = n - done > 0x40000000 ? 0x40000000 : n - done;
        struct ov ov = {0, 0, (U4)(pos + done), (U4)((U8)(pos + done) >> 32), 0};
        U4 did = 0;
        const int file = o->kind == F_FILE;
        const long ok = wr ? K(WriteFile, o->h, L(buf + done), k, L(&did), file ? L(&ov) : 0) :
                             K(ReadFile, o->h, L(buf + done), k, L(&did), file ? L(&ov) : 0);
        if (!(int)ok) {
            const long e = werr();
            if (done || (!wr && (e == -EPIPE || !e))) return done;
            return e;
        }
        done += did;
        if (!did || !file || did < k) break;
    }
    return done;
}
static long file_size(struct ofd *o) { long s = 0; return (int)K(GetFileSizeEx, o->h, L(&s)) ? s : -1; }
static long do_rw(long fd, int wr, char *buf, long n, long pos, int at)
{
    struct ofd *o = fd_get(fd);
    long r;
    if (!o) return -EBADF;
    if (o->kind == F_DIR) { ofd_drop(o); return -EISDIR; }
    if (o->kind != F_FILE) r = at ? -ESPIPE : rw(o, wr, buf, n, 0);
    else if (at) r = rw(o, wr, buf, n, pos);
    else {
        __lock(&o->lock);
        if (wr && (o->flags & 02000)) o->pos = file_size(o);
        r = rw(o, wr, buf, n, o->pos);
        if (r > 0) o->pos += r;
        __unlock(&o->lock);
    }
    ofd_drop(o);
    return r;
}
struct iov { char *p; size_t n; };
static long do_rwv(long fd, int wr, const struct iov *v, long nv, long pos, int at)
{
    long t = 0;
    for (long i = 0; i < nv; i++) {
        if (!v[i].n) continue;
        const long r = do_rw(fd, wr, v[i].p, L(v[i].n), pos + t, at);
        if (r < 0) return t ? t : r;
        t += r;
        if (r < L(v[i].n)) break;
    }
    return t;
}

/* ---- stat ---- */
struct finfo { U4 attr; U4 ct[2], at[2], wt[2]; U4 vol, szhi, szlo, nlink, ixhi, ixlo; };
static struct timespec ft(const U4 *t)
{
    const long v = (long)((U8)t[1] << 32 | t[0]) - 116444736000000000L;
    return (struct timespec){v / 10000000, v % 10000000 * 100};
}
static long stat_h(long h, struct stat *st)
{
    struct finfo f;
    if (!(int)K(GetFileInformationByHandle, h, L(&f))) return werr();
    memset(st, 0, sizeof *st);
    st->st_dev = f.vol; st->st_ino = (U8)f.ixhi << 32 | f.ixlo; st->st_nlink = f.nlink;
    st->st_mode = (f.attr & 16 ? S_IFDIR | 0755 : S_IFREG | 0755) & (f.attr & 1 ? ~0222u : ~0u);
    st->st_size = f.attr & 16 ? 0 : (long)((U8)f.szhi << 32 | f.szlo);
    st->st_blksize = 4096; st->st_blocks = (st->st_size + 511) / 512;
    st->st_atim = ft(f.at); st->st_mtim = ft(f.wt); st->st_ctim = ft(f.wt);
    return 0;
}
static long do_stat(long dir, const char *path, struct stat *st)
{
    W w[PATHW];
    const long e = wpath(dir, path, w);
    if (e) return e;
    if (!strcmp(path, "/dev/null")) { memset(st, 0, sizeof *st); st->st_mode = S_IFCHR | 0666; return 0; }
    const long h = K(CreateFileW, L(w), 0x80, 7, 0, 3, 0x02000000, 0);
    if (h == BAD) return werr();
    const long r = stat_h(h, st);
    K(CloseHandle, h);
    return r;
}
static long do_fstat(long fd, struct stat *st)
{
    struct ofd *o = fd_get(fd);
    long r = 0;
    if (!o) return -EBADF;
    if (o->kind == F_FILE) r = stat_h(o->h, st);
    else if (o->kind == F_DIR) {
        const long h = K(CreateFileW, L(o->path), 0x80, 7, 0, 3, 0x02000000, 0);
        r = h == BAD ? werr() : stat_h(h, st);
        if (h != BAD) K(CloseHandle, h);
    } else { memset(st, 0, sizeof *st); st->st_mode = o->kind == F_PIPE ? S_IFIFO | 0600 : S_IFCHR | 0620; st->st_blksize = 4096; }
    ofd_drop(o);
    return r;
}

/* ---- directories: linux_dirent64 records ---- */
struct fdata { U4 attr; U4 t[6]; U4 szhi, szlo, r0, r1; W name[260], alt[14]; U4 pad[4]; };
static long do_getdents(long fd, char *buf, long cap)
{
    struct ofd *o = fd_get(fd);
    struct fdata d;
    long n = 0, r;
    if (!o) return -EBADF;
    if (o->kind != F_DIR) { ofd_drop(o); return -ENOTDIR; }
    __lock(&o->lock);
    while (!o->eof && n + 24 + 3 * 260 + 8 <= cap) { /* (a name of 260 units is at most 780 bytes) */
        if (!o->find) {
            W w[PATHW];
            const size_t l = wlen(o->path);
            memcpy(w, o->path, l * 2);
            w[l] = '\\'; w[l + 1] = '*'; w[l + 2] = 0;
            r = K(FindFirstFileExW, L(w), 1, L(&d), 0, 0, 2);
            if (r == BAD) { o->eof = 1; r = werr(); __unlock(&o->lock); ofd_drop(o); return r; }
            o->find = r;
        } else if (!(int)K(FindNextFileW, o->find, L(&d))) { o->eof = 1; break; }
        char *e = buf + n;
        const long m = K(WideCharToMultiByte, 65001, 0, L(d.name), -1, L(e + 19), 3 * 260, 0, 0);
        const long len = (19 + m + 7) & ~7L;
        *(U8 *)e = 1; *(long *)(e + 8) = ++o->pos; *(unsigned short *)(e + 16) = (unsigned short)len;
        e[18] = (d.attr & 0x400) ? 0 : (d.attr & 16) ? 4 : 8;
        n += len;
    }
    __unlock(&o->lock);
    ofd_drop(o);
    return n;
}

/* ---- memory ---- */
struct minfo { char *base, *abase; U4 aprot, p0; U8 size; U4 state, prot, type, p1; };
static long vprot(long p) { return p == 0 ? 1 : (p & 4) ? ((p & 2) ? 0x40 : 0x20) : (p & 2) ? 4 : 2; }
static long do_munmap(char *a, long n)
{
    struct minfo m;
    n = (n + 4095) & ~4095L;
    while (n > 0) {
        if (!K(VirtualQuery, L(a), L(&m), sizeof m)) return -EINVAL;
        long k = L(m.size) - (a - m.base);
        if (k > n) k = n;
        if (m.state != 0x10000 && m.type == 0x40000) K(UnmapViewOfFile, L(m.abase));
        else if (m.state != 0x10000) {
            char *q = m.abase, *ab = q;
            const U4 ap = m.aprot;
            if (m.state == 0x1000) K(VirtualFree, L(a), k, 0x4000);
            /* the allocation goes when nothing of it is left (one made PROT_NONE is reserved on purpose: whole or not at all) */
            int left = ap == 1 && !(a == ab && k == n);
            while (!left && K(VirtualQuery, L(q), L(&m), sizeof m) && m.abase == ab && m.state != 0x10000) {
                left = ap == 1 ? q >= a + n : m.state == 0x1000;
                q += m.size;
            }
            if (!left) K(VirtualFree, L(ab), 0, 0x8000);
        }
        a += k; n -= k;
    }
    return 0;
}
static long do_mmap(long addr, long n, long prot, long fl, long fd, long off)
{
    const int anon = (fl & 0x20) != 0, fixed = (fl & 0x10) != 0;
    long p;
    if (n <= 0) return -EINVAL;
    n = (n + 4095) & ~4095L;
    if (!anon && !fixed && !(off & 65535) && !((prot & 2) && !(fl & 1) && (prot & 4))) {
        struct ofd *o = fd_get(fd);
        if (!o) return -EBADF;
        if (o->kind != F_FILE) { ofd_drop(o); return -ENODEV; }
        const int shw = (fl & 1) && (prot & 2);
        const long sz = file_size(o), m = sz > off ? K(CreateFileMappingW, o->h, 0, shw ? 4 : 2, 0, 0, 0) : 0;
        p = m ? K(MapViewOfFile, m, shw ? 2 : (prot & 2) ? 1 : 4, off >> 32, off & 0xffffffffL, sz - off < n ? 0 : n) : 0;
        if (m) K(CloseHandle, m);
        ofd_drop(o);
        if (p) return p;
        if (shw) return -EACCES;
    }
    if (fixed && !anon && (fl & 1)) { /* (windll.c) */
        struct ofd *o = fd_get(fd);
        if (!o) return -EBADF;
        p = o->kind == F_FILE ? __win_map_fixed((char *)addr, n, o->h, off, prot) : -ENODEV;
        ofd_drop(o);
        return p;
    }
    if (fixed) {
        struct minfo m;
        if (!K(VirtualQuery, addr, L(&m), sizeof m)) return -EINVAL;
        if (m.state != 0x10000 && m.type == 0x40000) { /* a mapped file: it goes, nothing takes its place but pages of its own */
            do_munmap((char *)addr, n);
            m.state = 0x10000;
        }
        if (m.state == 0x10000 && !prot) return (p = K(VirtualAlloc, addr, n, 0x2000, 1)) ? p : -ENOMEM;
        if (m.state != 0x10000) {
            K(VirtualFree, addr, n, 0x4000);
            p = K(VirtualAlloc, addr, n, 0x1000, 4);
        } else p = K(VirtualAlloc, addr, n, 0x3000, 4);
    } else p = K(VirtualAlloc, 0, n, prot || !anon ? 0x3000 : 0x2000, prot || !anon ? 4 : 1);
    if (!p) return -ENOMEM;
    if (!anon) {
        const long r = do_rw(fd, 0, (char *)p, n, off, 1);
        if (r < 0) { do_munmap((char *)p, n); return r; }
    }
    if (prot != 3 && (prot || fixed || !anon)) { U4 old; K(VirtualProtect, p, n, vprot(prot), L(&old)); }
    return p;
}
static long do_mprotect(char *a, long n, long prot)
{
    struct minfo m;
    U4 old;
    n = (n + 4095) & ~4095L;
    while (n > 0) {
        if (!K(VirtualQuery, L(a), L(&m), sizeof m) || m.state == 0x10000) return -ENOMEM;
        long k = L(m.size) - (a - m.base);
        if (k > n) k = n;
        if (m.state == 0x2000) { if (prot && !K(VirtualAlloc, L(a), k, 0x1000, vprot(prot))) return -ENOMEM; }
        else if (!(int)K(VirtualProtect, L(a), k, vprot(prot), L(&old))) return -EACCES;
        a += k; n -= k;
    }
    return 0;
}

/* ---- time ---- */
static long do_clock(long id, struct timespec *ts)
{
    if (id == 0 || id == 5) { U4 t[2]; K(GetSystemTimePreciseAsFileTime, L(t)); *ts = ft(t); return 0; }
    if (id == 2 || id == 3) {
        U4 c[2], x[2]; long k = 0, u = 0;
        if (id == 2) K(GetProcessTimes, -1, L(c), L(x), L(&k), L(&u)); else K(GetThreadTimes, -2, L(c), L(x), L(&k), L(&u));
        k += u; ts->tv_sec = k / 10000000; ts->tv_nsec = k % 10000000 * 100;
        return 0;
    }
    static long f;
    long t;
    if (!f) { long g; K(QueryPerformanceFrequency, L(&g)); f = g; }
    K(QueryPerformanceCounter, L(&t));
    ts->tv_sec = t / f; ts->tv_nsec = t % f * 1000000000 / f;
    return 0;
}
static long to_ms(const struct timespec *t) { return t->tv_sec > 2000000 ? 2000000000L : t->tv_sec * 1000 + (t->tv_nsec + 999999) / 1000000; }

/* ---- threads ---- */
static __thread int *clear_tid;
struct wstart { int (*fn)(void *); void *arg, *fs; int *ptid, *ctid; };

static long do_futex(int *a, long op, int val, const struct timespec *t)
{
    op &= 127;
    if (op == 0) {
        if (__atomic_load_n(a, __ATOMIC_SEQ_CST) != val) return -EAGAIN;
        if ((int)K(WaitOnAddress, L(a), L(&val), 4, t ? to_ms(t) : 0xffffffffL)) return 0;
        return (U4)K0(GetLastError) == 1460 ? -ETIMEDOUT : 0;
    }
    if (op == 1) { if (val == 1) K(WakeByAddressSingle, L(a)); else K(WakeByAddressAll, L(a)); return 0; }
    return -ENOSYS;
}
[[noreturn]] static void thread_end(void)
{
    int *c = clear_tid;
    if (c) { __atomic_store_n(c, 0, __ATOMIC_SEQ_CST); K(WakeByAddressAll, L(c)); }
    for (;;) K(ExitThread, 0);
}
void __win_thread_main(struct wstart *s)
{
    const struct wstart w = *s;
    __win_set_fs(w.fs);
    clear_tid = w.ctid;
    hfree(s);
    w.fn(w.arg);
    thread_end();
}
long __clone(int (*fn)(void *), void *stack, long flags, void *arg, int *ptid, void *tls, int *ctid)
{
    (void)stack; (void)flags;
    struct wstart *s = halloc(sizeof *s);
    if (!s) return -ENOMEM;
    char *fs = (char *)tls + __tls.bias + __tls.memsz - __TCB_SIZE;
    *(char **)fs = fs;
    *s = (struct wstart){fn, arg, fs, ptid, ctid};
    U4 id = 0;
    /* (the whole stack committed: see pe.c. Suspended until its id is in place) */
    const long h = K(CreateThread, 0, L(((struct __pthread *)arg)->stack_size), L(__win_thread_entry), L(s), 4, L(&id));
    if (!h) { hfree(s); return -EAGAIN; }
    *ptid = (int)id;
    K(ResumeThread, h);
    K(CloseHandle, h);
    return (long)id;
}
void __set_tp(void *tp)
{
    char *fs = (char *)tp + __tls.bias + __tls.memsz - __TCB_SIZE;
    *(char **)fs = fs;
    __win_set_fs(fs);
}
void __unmap_exit(void *map, size_t size)
{
    do_munmap(map, L(size));
    for (;;) K(ExitThread, 0);
}

static long ncpu(void) { U4 i[12]; K(GetSystemInfo, L(i)); return i[8]; }

long __syscall(long n, long a, long b, long c, long d, long e, long f)
{
    W w[PATHW], w2[PATHW];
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
    case 257: return do_open(a, (const char *)b, c, d);
    case 3:
        if (a < 0 || a >= NFD) return -EBADF;
        __lock(&fd_lock); o = fds[a]; fds[a] = 0; __unlock(&fd_lock);
        if (!o) return -EBADF;
        ofd_drop(o);
        return 0;
    case 8:
        if (!(o = fd_get(a))) return -EBADF;
        if (o->kind == F_DIR) { if (o->find) K(FindClose, o->find); o->find = 0; o->eof = 0; o->pos = 0; r = 0; }
        else if (o->kind != F_FILE) r = -ESPIPE;
        else {
            __lock(&o->lock);
            r = b + (c == 1 ? o->pos : c == 2 ? file_size(o) : 0);
            if (r < 0 || c > 2) r = -EINVAL; else o->pos = r;
            __unlock(&o->lock);
        }
        ofd_drop(o);
        return r;
    case 5: return do_fstat(a, (struct stat *)b);
    case 262: return (d & 0x1000) && !*(const char *)b ? do_fstat(a, (struct stat *)c) : do_stat(a, (const char *)b, (struct stat *)c);
    case 217: return do_getdents(a, (char *)b, c);
    case 9: return do_mmap(a, b, c, d, e, f);
    case 10: return do_mprotect((char *)a, b, c);
    case 11: return do_munmap((char *)a, b);
    case 25:
        if (c <= b) return a;
        if (!(d & 1)) return -ENOMEM;
        r = do_mmap(0, c, 3, 0x22, -1, 0);
        if (r < 0) return r;
        memcpy((void *)r, (void *)a, (size_t)b);
        do_munmap((char *)a, b);
        return r;
    case 28: return 0; /* madvise */
    case 221: return 0; /* fadvise64 */
    case 149: case 150: return 0; /* mlock, munlock */
    case 12: return 0; /* brk */
    case 32: case 292: case 33:
        if (!(o = fd_get(a))) return -EBADF; /* (its reference is the new number's) */
        if (n == 32) { r = fd_put(o, 0); if (r < 0) ofd_drop(o); return r; }
        if (b < 0 || b >= NFD) { ofd_drop(o); return -EBADF; }
        { __lock(&fd_lock); struct ofd *old = fds[b]; fds[b] = o; __unlock(&fd_lock); if (old) ofd_drop(old); }
        return b;
    case 72:
        if (!(o = fd_get(a))) return -EBADF;
        if (b == 0 || b == 1030) { r = fd_put(o, (int)c); if (r < 0) ofd_drop(o); return r; }
        r = b == 3 ? o->flags & ~0100 : 0; /* F_GETFL; the close-on-exec flag and the locks: nothing to do yet */
        ofd_drop(o);
        return r;
    case 16:
        if (!(o = fd_get(a))) return -EBADF;
        r = -ENOTTY;
        if (o->kind == F_CHAR && b == 0x5401) { U4 m; if ((int)K(GetConsoleMode, o->h, L(&m))) memset((void *)c, 0, 36), r = 0; }
        if (o->kind == F_CHAR && b == 0x5413) {
            short s[11];
            if ((int)K(GetConsoleScreenBufferInfo, o->h, L(s))) {
                unsigned short *z = (unsigned short *)c;
                z[0] = (unsigned short)(s[8] - s[6] + 1); z[1] = (unsigned short)(s[7] - s[5] + 1); z[2] = z[3] = 0; r = 0;
            }
        }
        ofd_drop(o);
        return r;
    case 293: {
        long h[2], fa, fb;
        if (!(int)K(CreatePipe, L(&h[0]), L(&h[1]), 0, 65536)) return werr();
        if ((fa = fd_new(h[0], F_PIPE, 0, 0)) < 0) return fa;
        if ((fb = fd_new(h[1], F_PIPE, 1, 0)) < 0) return fb;
        ((int *)a)[0] = (int)fa; ((int *)a)[1] = (int)fb;
        return 0;
    }
    case 74: case 75:
        if (!(o = fd_get(a))) return -EBADF;
        if (o->kind == F_FILE && (o->flags & 3)) K(FlushFileBuffers, o->h);
        ofd_drop(o);
        return 0;
    case 77: {
        if (!(o = fd_get(a))) return -EBADF;
        long sz = b;
        r = (int)K(SetFileInformationByHandle, o->h, 6 /* FileEndOfFileInfo */, L(&sz), 8) ? 0 : werr();
        ofd_drop(o);
        return r;
    }
    case 285: /* fallocate: the size alone */
        if (b || !(o = fd_get(a))) return b ? -EOPNOTSUPP : -EBADF;
        r = 0;
        if (file_size(o) < c + d) { long sz = c + d; r = (int)K(SetFileInformationByHandle, o->h, 6, L(&sz), 8) ? 0 : werr(); }
        ofd_drop(o);
        return r;
    case 73: { /* flock */
        struct ov ov = {0, 0, 0, 0x7fffffff, 0}; /* (a byte no one reads: Windows' locks are enforced) */
        if (!(o = fd_get(a))) return -EBADF;
        if (b & 8) { K(UnlockFileEx, o->h, 0, 1, 0, L(&ov)); r = 0; }
        else r = (int)K(LockFileEx, o->h, ((b & 2) ? 2 : 0) | ((b & 4) ? 1 : 0), 0, 1, 0, L(&ov)) ? 0 : -EAGAIN;
        ofd_drop(o);
        return r;
    }
    case 258:
        if ((r = wpath(a, (const char *)b, w))) return r;
        return (int)K(CreateDirectoryW, L(w), 0) ? 0 : werr();
    case 263:
        if ((r = wpath(a, (const char *)b, w))) return r;
        if (c & 0x200) return (int)K(RemoveDirectoryW, L(w)) ? 0 : werr();
        { const U4 at = (U4)K(GetFileAttributesW, L(w)); if (at != ~0u && (at & 16)) return -EISDIR;
          if (at != ~0u && (at & 1)) K(SetFileAttributesW, L(w), at & ~1u); }
        return (int)K(DeleteFileW, L(w)) ? 0 : werr();
    case 264: case 316: {
        if ((r = wpath(a, (const char *)b, w)) || (r = wpath(c, (const char *)d, w2))) return r;
        /* over a file that is open, as POSIX has it (FileRenameInfoEx); else the plain way */
        struct { U4 flags, pad; long root; U4 len; W name[PATHW]; } ri = {3, 0, 0, (U4)(wlen(w2) * 2), {0}};
        memcpy(ri.name, w2, ri.len);
        const long h = K(CreateFileW, L(w), 0x00010000, 7, 0, 3, 0x02200000, 0);
        if (h == BAD) return werr();
        const int ok = (int)K(SetFileInformationByHandle, h, 22, L(&ri), sizeof ri);
        K(CloseHandle, h);
        if (ok) return 0;
        return (int)K(MoveFileExW, L(w), L(w2), 1) ? 0 : werr();
    }
    case 265:
        if ((r = wpath(a, (const char *)b, w)) || (r = wpath(c, (const char *)d, w2))) return r;
        return (int)K(CreateHardLinkW, L(w2), L(w), 0) ? 0 : werr();
    case 267:
        if (!strcmp((const char *)b, "/proc/self/exe")) {
            char t[PATHW * 3];
            K(GetModuleFileNameW, 0, L(w), PATHW);
            if ((r = to_utf8(w, t, sizeof t)) < 0) return r;
            r = r - 1 < d ? r - 1 : d;
            memcpy((char *)c, t, (size_t)r);
            return r;
        }
        return -EINVAL;
    case 269: case 439: {
        if ((r = wpath(a, (const char *)b, w))) return r;
        const U4 at = (U4)K(GetFileAttributesW, L(w));
        if (at == ~0u) return strcmp((const char *)b, "/dev/null") ? werr() : 0;
        return (c & 2) && (at & 1) && !(at & 16) ? -EACCES : 0;
    }
    case 268: case 91: case 260: case 93: case 280: return 0; /* chmod, chown, utimensat: nothing kept yet */
    case 79:
        if (!K(GetCurrentDirectoryW, PATHW, L(w))) return werr();
        return to_utf8(w, (char *)a, b);
    case 80:
        if ((r = wpath(-100, (const char *)a, w))) return r;
        return (int)K(SetCurrentDirectoryW, L(w)) ? 0 : werr();
    case 228: return do_clock(a, (struct timespec *)b);
    case 229: ((struct timespec *)b)->tv_sec = 0; ((struct timespec *)b)->tv_nsec = 100; return 0;
    case 35: K(Sleep, to_ms((const struct timespec *)a)); return 0;
    case 230: {
        struct timespec t = *(const struct timespec *)c, now;
        if (b & 1) {
            do_clock(a, &now);
            t.tv_sec -= now.tv_sec; t.tv_nsec -= now.tv_nsec;
            if (t.tv_nsec < 0) t.tv_nsec += 1000000000, t.tv_sec--;
            if (t.tv_sec < 0) return 0;
        }
        K(Sleep, to_ms(&t));
        return 0;
    }
    case 24: K0(SwitchToThread); return 0;
    case 39: return K0(GetCurrentProcessId);
    case 186: return K0(GetCurrentThreadId);
    case 218: clear_tid = (int *)a; return K0(GetCurrentThreadId);
    case 202: return do_futex((int *)a, b, (int)c, (const struct timespec *)d);
    case 60: thread_end();
    case 231: for (;;) K(ExitProcess, a & 255);
    case 204: {
        long k = ncpu();
        memset((void *)c, 0, (size_t)b);
        for (long i = 0; i < k && i < b * 8; i++) ((unsigned char *)c)[i >> 3] |= (unsigned char)(1 << (i & 7));
        return b < 128 ? b : 128;
    }
    case 203: return 0;
    case 309: *(int *)a = (int)K0(GetCurrentProcessorNumber); return 0;
    case 318: {
        static void *fn;
        if (!fn) fn = (void *)__wincall(__win_iat[0], 2, (long[]){L(dll("bcryptprimitives.dll")), L("ProcessPrng")});
        if (!fn) return -ENOSYS;
        __wincall(fn, 2, (long[]){a, b});
        return b;
    }
    case 63: {
        static const char *const s[6] = {"Windows", "windows", "10.0", "mcc", "x86_64", ""};
        for (int i = 0; i < 6; i++) strcpy((char *)a + 65 * i, s[i]);
        return 0;
    }
    case 99: { /* sysinfo */
        struct { U4 len, load; U8 total, avail, x[5]; } m = {.len = 64};
        K(GlobalMemoryStatusEx, L(&m));
        U8 *s = (U8 *)a;
        memset(s, 0, 112);
        s[0] = (U8)K0(GetTickCount64) / 1000; s[4] = m.total; s[5] = m.avail; *(U4 *)((char *)a + 104) = 1;
        return 0;
    }
    case 98: memset((void *)b, 0, 144); { struct timespec t; do_clock(2, &t); *(long *)b = t.tv_sec; ((long *)b)[1] = t.tv_nsec / 1000; } return 0;
    case 302: if (d) { ((U8 *)d)[0] = b == 3 ? 0x800000 : b == 7 ? NFD : ~0ul; ((U8 *)d)[1] = ((U8 *)d)[0]; } return 0;
    case 102: case 104: case 107: case 108: return 1000;
    case 110: return 1;
    case 13: case 14: case 131: return 0; /* signals: no handler is ever called yet */
    case 157: return 0;
    case 62: case 234: if ((n == 62 ? b : c) == 6) K(ExitProcess, 134); return (n == 62 ? b : c) ? -ENOSYS : 0;
    default: return -ENOSYS;
    }
}

/* ---- the start ---- */
void __win_start(void)
{
    static long sp[4096];
    long nsp = 0;
    /* the TEB slot the compiler's code reads: TlsAlloc until it gives number 63, then the others back */
    U4 got[64], ng = 0, t;
    while ((t = (U4)K0(TlsAlloc)) < 63 && ng < 64) got[ng++] = t;
    if (t != 63) __win_sym("TLS slot 63 (taken)");
    while (ng) K(TlsFree, got[--ng]);

    /* Windows runs a program without a window in front at the lower clock it calls efficient (measured: integer
       arithmetic 2.4 s, 1.2 s with this), unless the program says that it is not to: ProcessPowerThrottling, no
       throttling of the execution speed. */
    { const U4 speed[3] = {1, 1, 0}; K(SetProcessInformation, -1, 4, L(speed), sizeof speed); }

    for (int i = 0; i < 3; i++) {
        const long h = K(GetStdHandle, -10 - i);
        if (!h || h == BAD) continue;
        const long type = K(GetFileType, h);
        std[i] = (struct ofd){.h = h, .refs = 2, .kind = type == 1 ? F_FILE : type == 3 ? F_PIPE : F_CHAR, .flags = i ? 1 : 0};
        if (type == 1) { long z = 0; K(SetFilePointerEx, h, 0, L(&std[i].pos), 1); (void)z; if (i) std[i].flags |= 02000; }
        fds[i] = &std[i];
    }

    /* argv: the command line taken apart as Microsoft's C run time does */
    const W *cl = (const W *)K0(GetCommandLineW);
    const size_t cn = wlen(cl);
    W *wb = halloc((cn + 2) * 2);
    char *ab = halloc(3 * cn + 8);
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
        if (argc < 2000) sp[1 + argc++] = L(ab);
        ab += K(WideCharToMultiByte, 65001, 0, L(wb), -1, L(ab), L(3 * k + 1), 0, 0);
    }
    if (argc) for (char *s = (char *)sp[1]; *s; s++) if (*s == '\\') *s = '/';
    sp[0] = argc;
    nsp = argc + 2;
    const W *ev = (const W *)K0(GetEnvironmentStringsW);
    int home = 0;
    const char *prof = 0;
    for (; *ev; ev += wlen(ev) + 1) {
        const size_t k = wlen(ev);
        if (*ev == '=' || nsp > 4000) continue;
        char *s = halloc(3 * k + 1);
        K(WideCharToMultiByte, 65001, 0, L(ev), -1, L(s), L(3 * k + 1), 0, 0);
        if (!strncmp(s, "Path=", 5)) memcpy(s, "PATH", 4);
        if (!strncmp(s, "HOME=", 5)) home = 1;
        if (!strncmp(s, "USERPROFILE=", 12)) prof = s + 12;
        sp[nsp++] = L(s);
    }
    if (!home && prof) { /* HOME: the user's directory */
        char *s = halloc(strlen(prof) + 6);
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
    __libc_start(sp);
}

void __restore_rt(void) { __builtin_trap(); } /* (named in sigaction; Windows never returns through it) */

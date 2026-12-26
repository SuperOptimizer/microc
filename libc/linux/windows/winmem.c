/* winmem.c - mmap and its kin on VirtualAlloc and sections, and this layer's own small allocator. Everything lies in
   one range of addresses (the arena) where Windows puts nothing by itself, so that a forked child can have it all at
   the same places. */
#include "win.h"

struct minfo { char *base, *abase; U4 aprot, p0; U8 size; U4 state, prot, type, p1; };
enum { COMMIT = 0x1000, RESERVE = 0x2000, FREE = 0x10000, MAPPED = 0x40000 };
#define UP(n, a) (((n) + (a) - 1) & ~((long)(a) - 1))
/* what is reserved for n bytes: addresses cost nothing, and a large block that grows (realloc) then need not move */
static long grow(long n)
{
    const long k = n < 1 << 17 || n > 1L << 36 ? n : n < 1 << 20 ? 8 * n : 8 * n < 1L << 30 ? 1L << 30 : 8 * n;
    return UP(k, 65536);
}

/* what is mapped from a section, and what is reserved and gets its memory at the first touch. span: what the program was
   given, from base; a file's mapping may be longer than the file (size), which is what Windows maps */
struct region { char *base; long size, view, section, off, asked, span; U4 prot; char shared, lazy; };
#define NREGION 4096
static struct region regions[NREGION];
static int nregion;
static volatile int rlock, alock;

static long vprot(long p) { return p == 0 ? 1 : (p & 4) ? ((p & 2) ? 0x40 : 0x20) : (p & 2) ? 4 : 2; }

static struct region *region_new(void)
{
    for (int i = 0; i < nregion; i++) if (!regions[i].base) return &regions[i];
    return nregion < NREGION ? &regions[nregion++] : 0;
}
/* What was unmapped of a reservation of which the rest is still in use. Windows gives a reservation back whole or not at
   all, and a page unmapped looks like one never touched: noted here until all of it is. (No room: it is never given back.)
   Under rlock */
static struct hole { char *lo, *hi; } holes[1024];
static int nholes;
static void hole_cut(char *lo, char *hi)
{
    for (int i = nholes; i-- > 0; ) {
        struct hole *const h = &holes[i], was = *h;
        if (was.hi <= lo || was.lo >= hi) continue;
        if (was.lo < lo) h->hi = lo;
        else if (was.hi > hi) h->lo = hi;
        else *h = holes[--nholes];
        if (was.lo < lo && was.hi > hi && nholes < ARRAY(holes)) holes[nholes++] = (struct hole){hi, was.hi};
    }
}
/* [lo, hi) goes too: whether nothing of the reservation [from, to) is left */
static int hole_add(char *lo, char *hi, const char *from, const char *to)
{
    for (int i = nholes; i-- > 0; ) {
        const struct hole h = holes[i];
        if (h.hi < lo || h.lo > hi || h.hi <= from || h.lo >= to) continue;
        if (h.lo < lo) lo = h.lo;
        if (h.hi > hi) hi = h.hi;
        holes[i] = holes[--nholes];
    }
    if (lo <= from && hi >= to) return 1;
    if (nholes < ARRAY(holes)) holes[nholes++] = (struct hole){lo, hi};
    return 0;
}
/* memory that was unmapped there is in use again */
static void reused(char *a, long n)
{
    if (!nholes) return;
    __lock(&rlock);
    hole_cut(a, a + n);
    __unlock(&rlock);
}
static struct region *region_at(const char *a)
{
    for (int i = 0; i < nregion; i++) if (regions[i].base && a >= regions[i].base && a < regions[i].base + regions[i].size) return &regions[i];
    return 0;
}

struct areq { long lo, hi, align; };
struct xparam { U8 type; const void *p; };
static long reserve(long n, long type, long prot)
{
    static const struct areq r = {ARENA_LO, ARENA_HI - 1, 0};
    const struct xparam x = {1, &r};
    return K(VirtualAlloc2, -1, 0, n, type, prot, L(&x), 1);
}
static int is_free(char *a, long n)
{
    struct minfo m;
    while (n > 0) {
        if (!K(VirtualQuery, L(a), L(&m), sizeof m) || m.state != FREE) return 0;
        n -= L(m.size) - (a - m.base); a = m.base + m.size;
    }
    return 1;
}

/* [p, p + n), reserved, gets its memory as it is touched; asked: as much of it as the program knows of. 0: too many
   regions, and it is given back */
static int region_lazy(long p, long n, long asked)
{
    __lock(&rlock);
    struct region *r = region_new();
    if (r) {
        r->size = n; r->view = r->section = r->off = 0; r->asked = r->span = asked; r->prot = 4; r->shared = 0; r->lazy = 1;
        __atomic_store_n(&r->base, (char *)p, __ATOMIC_RELEASE);
    }
    __unlock(&rlock);
    if (!r) K(VirtualFree, p, 0, 0x8000);
    return r != 0;
}

/* Windows promises no more than the memory and its page file hold, touched or not, and a program with much memory on a GPU
   has as much again promised to it: the limit comes with gigabytes still free. Whoever is refused at the first touch cannot
   be told, so it waits a while for others to give some back (a trainer that writes its state), and then the report of its
   death says what was missing (winsig.c) instead of an address alone */
struct meminfo { U4 len, load; U8 ram, ramfree, all, allfree, virt, virtfree, ext; };
char *__w_nomem;   /* where a touch got no memory at last */
void __w_memsay(char *b, const char *s)
{
    struct meminfo m = {.len = sizeof m};
    K(GlobalMemoryStatusEx, L(&m));
    const U8 n[2] = {(m.all - m.allfree) >> 20, m.all >> 20};
    b = stpcpy(stpcpy(b, s), ": Windows has promised ");
    for (int k = 0; k < 2; k++) {   /* (in GB, a decimal) */
        char d[24], *q = d + 23;
        U8 v = n[k] * 10 / 1024, i = 0;
        *q = 0;
        do { if (i++ == 1) *--q = '.'; *--q = (char)('0' + v % 10); v /= 10; } while (v || i < 2);
        b = stpcpy(stpcpy(b, q), k ? " GB of memory and page file" : " of its ");
    }
    strcpy(b, "\n");
}
static int commit_wait(char *b, char *e)
{
    enum { STEP = 50, MOST = 30000 };
    for (int ms = 0;; ms += STEP) {
        if (K(VirtualAlloc, L(b), e - b, COMMIT, 4)) return 1;
        const int err = (int)K(GetLastError, 0);
        if ((err != 1455 && err != 8 && err != 1450) || ms >= MOST) return 0; /* (no more to promise; no memory; no resources) */
        if (ms == 1000) {
            static int said;
            char s[200];
            if (!__atomic_exchange_n(&said, 1, __ATOMIC_ACQ_REL)) __w_memsay(s, "waiting for memory, 30 s at most"), __w_say(s);
        }
        K(Sleep, STEP);
    }
}
int __w_lazy_fault(char *a)
{
    /* (no lock: the thread that faults may hold it. An entry is complete before its base is stored) */
    struct region *r = region_at(a);
    if (!r || !r->lazy) return 0;
    char *b = (char *)(L(a) & ~0x1fffffL), *e = b + 0x200000;
    if (b < r->base) b = r->base;
    if (e > r->base + r->size) e = r->base + r->size;
    struct minfo m;
    if (!K(VirtualQuery, L(a) & ~4095L, L(&m), sizeof m)) return 0;
    if (m.state == COMMIT) return (m.prot & 0xcc) != 0; /* another thread was first */
    if (m.base > b) b = m.base;
    if (m.base + m.size < e) e = m.base + m.size;
    if (commit_wait(b, e)) return 1;
    __atomic_store_n(&__w_nomem, b, __ATOMIC_RELEASE);
    return 0;
}
/* the same for all of [p, p + n), which Windows is to read or write itself: it does not fault its way through. How much
   of it had none (0: that was not what was wrong) */
int __w_lazy_commit(char *p, long n)
{
    int did = 0;
    struct minfo m;
    if (!nregion) return 0;
    for (char *a = (char *)(L(p) & ~4095L), *e = p + n; a < e; ) {
        if (!K(VirtualQuery, L(a), L(&m), sizeof m) || m.state == FREE) break;
        if (m.state == COMMIT) { a = m.base + m.size; continue; }
        if (!__w_lazy_fault(a)) break;
        did = 1;
    }
    return did;
}
int __w_lazy(const char *p, long n)
{
    if (!nregion || n <= 0) return 0;
    for (int i = 0; i < nregion; i++) if (regions[i].base && regions[i].lazy && p < regions[i].base + regions[i].size && p + n > regions[i].base) return 1;
    return 0;
}
int __w_shared(const void *a)
{
    if (!nregion) return 0;
    const struct region *r = region_at(a);
    return r && r->shared;
}

static void view_drop(struct region *r)
{
    if (r->section) K(UnmapViewOfFile, L(r->base)), K(CloseHandle, r->section);
    r->base = 0;
}

/* how long an allocation is */
static long extent(char *ab)
{
    struct { void *base; U4 prot, type; long size, commit, r[2]; } i = {0};
    long got = 0;
    struct minfo m;
    if (!(int)K(NtQueryVirtualMemory, -1, L(ab), 3 /* MemoryRegionInformation */, L(&i), sizeof i, L(&got)) && i.base == ab && i.size > 0) return i.size;
    char *q = ab;
    while (K(VirtualQuery, L(q), L(&m), sizeof m) && m.abase == ab && m.state != FREE) q += m.size;
    return q - ab;
}
long __w_munmap(char *a, long n)
{
    struct minfo m;
    if (n <= 0 || (L(a) & 4095)) return -EINVAL;
    n = UP(n, 4096);
    __lock(&rlock); /* (two threads that unmap the halves of one allocation: the second gives it back, once) */
    if (nregion) {
        for (int i = 0; i < nregion; i++) {
            struct region *r = &regions[i];
            char *base = r->base;
            if (!base || base + r->size <= a || base >= a + n || !r->section) continue;
            /* (a view starts at a multiple of 64 KB: what was asked for may start inside) */
            if (a <= base + r->view && a + n >= base + UP(r->size, 4096)) view_drop(r);
            else { U4 old; char *lo = a > base ? a : base, *hi = a + n < base + r->size ? a + n : base + r->size;
                   K(VirtualProtect, L(lo), hi - lo, 1, L(&old)); } /* part of a view: Windows keeps it */
        }
    }
    while (n > 0) {
        if (!K(VirtualQuery, L(a), L(&m), sizeof m)) { __unlock(&rlock); return -EINVAL; }
        long k = L(m.size) - (a - m.base);
        if (k > n) k = n;
        if (m.state != FREE && m.type != MAPPED) {
            char *q = m.abase, *ab = q;
            const U4 ap = m.aprot;
            struct region *r = nregion ? region_at(a) : 0;
            if (r && !r->lazy) r = 0;
            if (m.state == COMMIT) K(VirtualFree, L(a), k, 0x4000);
            /* the allocation goes when nothing of it is left: of one whose pages get their memory later (made PROT_NONE, or
               as it is touched) when all that was given to the program was unmapped, else when no page has memory */
            int left = 0;
            if (r) left = !hole_add(a, a + k, ab, ab + r->span);
            else if (ap == 1) left = !hole_add(a, a + k, ab, ab + extent(ab));
            else while (!left && K(VirtualQuery, L(q), L(&m), sizeof m) && m.abase == ab && m.state != FREE) {
                left = m.state == COMMIT;
                q += m.size;
            }
            if (!left) {
                if (r) r->base = 0;
                for (int i = 0; ap == 1 && i < nregion; i++) /* (it was a mapping's part behind its file's end) */
                    if (regions[i].base && regions[i].section && ab > regions[i].base && ab < regions[i].base + regions[i].span) regions[i].span = ab - regions[i].base;
                K(VirtualFree, L(ab), 0, 0x8000);
            }
        }
        a += k; n -= k;
    }
    __unlock(&rlock);
    return 0;
}

static long map_section(long section, long off, long n, long view, U4 pageprot, int shared, long at)
{
    static const struct areq q = {ARENA_LO, ARENA_HI - 1, 0};
    const struct xparam x = {1, &q};
    __lock(&rlock);
    struct region *r = region_new();
    long p = r ? K(MapViewOfFile3, section, -1, at, off, n, 0, pageprot, at ? 0 : L(&x), at ? 0 : 1) : 0;
    if (!p) { const long e = r ? __w_err() : -ENOMEM; __unlock(&rlock); return e; }
    struct minfo m;
    K(VirtualQuery, p, L(&m), sizeof m);
    r->size = n ? n : L(m.size); r->view = view; r->section = section; r->off = off; r->asked = n; r->span = UP(r->size, 4096); r->prot = pageprot;
    r->shared = (char)shared; r->lazy = 0;
    __atomic_store_n(&r->base, (char *)p, __ATOMIC_RELEASE);
    __unlock(&rlock);
    return p + view;
}

/* n bytes from a file's section, of which there are fewer (have; both from off): the addresses behind the file's end are the
   mapping's too, and nothing else may come to lie there. So a place is found for all of it, the file is mapped at its
   beginning and the rest reserved: from the next multiple of 64 KB, for in between Windows puts nothing. (Between the
   two steps another thread's allocation may take the place: then again) */
static long map_short(long section, long off, long have, long n, long view, U4 pageprot, int shared)
{
    const long front = UP(have, 65536);
    long p = -ENOMEM;
    for (int i = 0; i < 100; i++) {
        long at = 0;
        if (front < n) {
            if (!(at = reserve(n, RESERVE, 1))) return -ENOMEM;
            K(VirtualFree, at, 0, 0x8000);
        }
        p = map_section(section, off, have, view, pageprot, shared, at);
        if (p == -ENOMEM || (p < 0 && p > -4096 && !at)) return p;
        if (p < 0 && p > -4096) continue;
        const int ok = !at || K(VirtualAlloc, at + front, n - front, RESERVE, 1);
        __lock(&rlock);
        struct region *r = region_at((char *)p);
        if (r && ok) r->span = n;
        else if (r) K(UnmapViewOfFile, at), r->base = 0; /* (the section stays, for the next try) */
        __unlock(&rlock);
        if (ok) return p;
        p = -ENOMEM;
    }
    return p;
}

/* A file, shared, at a, where memory was reserved (PROT_NONE). Windows gives a reservation back whole or not at all and
   maps only where nothing is reserved: the reservation goes, the file is mapped, and what was left and right of it is
   reserved again. (Between the two another allocation of ours may come to lie there: then this fails.) */
static long map_over(char *a, long n, struct ofd *o, long off)
{
    struct minfo m;
    char *lo = 0, *hi = 0;
    if ((L(a) | off) & 65535) return -EINVAL;
    if (!K(VirtualQuery, L(a), L(&m), sizeof m)) return -EINVAL;
    if (m.state == RESERVE && m.type == 0x20000) {
        for (lo = hi = m.abase; K(VirtualQuery, L(hi), L(&m), sizeof m) && m.abase == lo && m.state != FREE; hi += m.size)
            if (m.state != RESERVE) return -ENOMEM;
        if (a + n > hi) return -ENOMEM;
    } else if (m.state != FREE) return -ENOMEM;
    const long s = K(CreateFileMappingW, o->h, L(__w_inherit), 4, L((U8)(off + n) >> 32), (off + n) & 0xffffffffL, 0);
    if (!s) return -EACCES;
    if (lo) K(VirtualFree, L(lo), 0, 0x8000);
    const long p = map_section(s, off, n, 0, 4, 1, L(a));
    const int ok = p == L(a);
    if (!ok) K(CloseHandle, s);
    if (lo && lo < a) K(VirtualAlloc, L(lo), ok ? a - lo : hi - lo, RESERVE, 1);
    if (hi && hi > a + n && ok) K(VirtualAlloc, L(a + n), hi - (a + n), RESERVE, 1);
    return ok ? p : -ENOMEM;
}

long __w_mmap(long addr, long n, long prot, long fl, long fd, long off)
{
    const int anon = (fl & 0x20) != 0, fixed = (fl & 0x10) != 0, noreplace = (fl & 0x100000) != 0;
    long p;
    if (n <= 0 || (off & 4095)) return -EINVAL;
    n = UP(n, 4096);
    if (anon && (fl & 1) && !fixed) { /* shared with the children fork makes */
        const long s = K(CreateFileMappingW, -1, L(__w_inherit), 4, L((U8)n >> 32), n & 0xffffffffL, 0);
        if (!s) return -ENOMEM;
        p = map_section(s, 0, n, 0, 4, 1, 0);
        if (p < 0 && p > -4096) K(CloseHandle, s);
        else if (prot != 3) __w_mprotect((char *)p, n, prot);
        return p;
    }
    if (!anon && !fixed && !(prot & 4)) {
        struct ofd *o = __w_fd(fd);
        if (!o) return -EBADF;
        if (o->kind == F_FILE) {
            const int shw = (fl & 1) && (o->flags & 3) == 2;
            const long view = off & 65535;
            long sz = 0;
            K(GetFileSizeEx, o->h, L(&sz));
            const long s = sz > off ? K(CreateFileMappingW, o->h, L(__w_inherit), shw ? 4 : 2, 0, 0, 0) : 0;
            if (s) {
                const U4 pp = shw ? 4 : (prot & 2) ? 8 : 2;
                p = sz - off < n ? map_short(s, off - view, sz - off + view, n + view, view, pp, (int)(fl & 1)) : map_section(s, off - view, n + view, view, pp, (int)(fl & 1), 0);
                if (p < 0 && p > -4096) K(CloseHandle, s);
                else {
                    __w_drop(o);
                    if (prot == 0 || (shw && !(prot & 2))) __w_mprotect((char *)p, n, prot);
                    return p;
                }
            }
            if ((fl & 1) && (prot & 2)) { __w_drop(o); return -EACCES; }
        } else if (o->kind != F_MEM && !(o->kind == F_DEV && o->pos == DEV_ZERO)) { __w_drop(o); return -ENODEV; }
        __w_drop(o);
    }
    if (fixed && !anon && (fl & 1)) { /* a file over what was reserved for it (cuMemMap on the CPU's run time) */
        struct ofd *o = __w_fd(fd);
        if (!o) return -EBADF;
        reused((char *)addr, n);
        p = o->kind == F_FILE ? map_over((char *)addr, n, o, off) : -ENODEV;
        __w_drop(o);
        if (p > 0 && prot != 3) __w_mprotect((char *)p, n, prot);
        return p;
    }
    if (fixed) {
        struct minfo m;
        long done = 0;
        if (addr & 4095) return -EINVAL;
        reused((char *)addr, n);
        while (done < n) { /* what is there: reserved, committed or free, piece by piece */
            char *a = (char *)addr + done;
            if (!K(VirtualQuery, L(a), L(&m), sizeof m)) return -EINVAL;
            long k = L(m.size) - (a - m.base);
            if (k > n - done) k = n - done;
            if (m.state == FREE) p = K(VirtualAlloc, L(a), k, prot || !anon ? COMMIT | RESERVE : RESERVE, prot || !anon ? 4 : 1);
            else {
                if (m.type == MAPPED) { /* whole views go; Windows keeps one of which a part is asked for */
                    __w_munmap(a, k);
                    if (K(VirtualQuery, L(a), L(&m), sizeof m) && m.state == FREE) continue;
                    return -EINVAL;
                }
                if (m.state == COMMIT) K(VirtualFree, L(a), k, 0x4000);
                p = prot || !anon ? K(VirtualAlloc, L(a), k, COMMIT, 4) : 1;
            }
            if (!p) return -ENOMEM;
            done += k;
        }
        p = addr;
    } else if (noreplace && addr) {
        if (!is_free((char *)addr, n)) return -EEXIST;
        if (prot && anon && (fl & 0x4000)) { /* (the sanitizer's shadow: 16 TB) */
            p = K(VirtualAlloc, addr, n, RESERVE, 4);
            return !p ? -EEXIST : region_lazy(p, n, n) ? p : -ENOMEM;
        }
        p = K(VirtualAlloc, addr, n, prot || !anon ? COMMIT | RESERVE : RESERVE, prot || !anon ? 4 : 1);
        if (!p) return -EEXIST;
    } else {
        /* (addresses go by 64 KB: the rest of the last one is reserved with it, for mremap) */
        long whole = grow(n);
        const int commit = prot || !anon;
        p = 0;
        if (commit && !(anon && (fl & 0x4000))) {
            p = whole == n ? reserve(n, COMMIT | RESERVE, 4) : reserve(whole, RESERVE, 4);
            if (!p && whole != UP(n, 65536)) p = reserve(whole = UP(n, 65536), RESERVE, 4); /* (addresses run out after all) */
            if (p && whole != n && !K(VirtualAlloc, p, n, COMMIT, 4)) { K(VirtualFree, p, 0, 0x8000); p = 0; }
        } else if (!commit) p = reserve(n, RESERVE, 1); /* (as long as asked: munmap tells by it when all is unmapped) */
        if (!p && commit && anon) { /* MAP_NORESERVE, or more than Windows will promise: committed as it is touched */
            p = reserve(whole, RESERVE, 4);
            if (!p) return -ENOMEM;
            /* (a small one waits for its memory here: it may be a stack, and a thread that has none for the next page of its
               stack is ended by Windows without a word: no handler can run on it) */
            if ((fl & 0x4000) || n > 16 << 20) return region_lazy(p, whole, n) ? p : -ENOMEM;
            if (!commit_wait((char *)p, (char *)p + n)) { K(VirtualFree, p, 0, 0x8000); return -ENOMEM; }
        }
        if (!p) return -ENOMEM;
    }
    if (!anon) {
        struct ofd *o = __w_fd(fd);
        const long r = o && o->kind == F_DEV ? 0 : __syscall(17, fd, p, n, off, 0, 0);
        if (o) __w_drop(o);
        if (r < 0) { if (!fixed) __w_munmap((char *)p, n); return r; }
    }
    if (prot != 3 && (prot || !anon)) { U4 old; K(VirtualProtect, p, n, vprot(prot), L(&old)); }
    if (prot & 4) K(FlushInstructionCache, -1, p, n);
    return p;
}

/* a lies in a file's mapping, behind the file's end: where the mapping ends, else 0 */
static char *past_file(const char *a)
{
    char *e = 0;
    if (!nregion) return 0;
    __lock(&rlock);
    for (int i = 0; i < nregion && !e; i++) {
        const struct region *r = &regions[i];
        if (r->base && r->section && a >= r->base + UP(r->size, 4096) && a < r->base + r->span) e = r->base + r->span;
    }
    __unlock(&rlock);
    return e;
}
long __w_mprotect(char *a, long n, long prot)
{
    struct minfo m;
    U4 old;
    n = UP(n, 4096);
    reused(a, n);
    while (n > 0) {
        if (!K(VirtualQuery, L(a), L(&m), sizeof m)) return -ENOMEM;
        long k = L(m.size) - (a - m.base);
        char *const end = m.state == COMMIT ? 0 : past_file(a);
        if (end && k > end - a) k = end - a;
        if (k > n) k = n;
        if (end) { a += k; n -= k; continue; } /* (what a mapping has behind its file's end stays without memory) */
        if (m.state == FREE) return -ENOMEM;
        if (m.state == RESERVE) { if (prot && !K(VirtualAlloc, L(a), k, COMMIT, vprot(prot))) return -ENOMEM; }
        else if (!(int)K(VirtualProtect, L(a), k, m.type == MAPPED && m.aprot == 8 && (prot & 2) ? 8 : vprot(prot), L(&old))) return -EACCES;
        if (prot & 4) K(FlushInstructionCache, -1, L(a), k);
        a += k; n -= k;
    }
    return 0;
}

/* what was given of a lazy region, from its beginning, is n long now */
static void given(long a, long old, long n)
{
    if (!nregion) return;
    __lock(&rlock);
    struct region *r = region_at((char *)a);
    if (r && r->lazy && L(r->base) + r->span == a + old) r->span = a + n - L(r->base);
    __unlock(&rlock);
}
long __w_mremap(long a, long old, long n, long fl)
{
    struct minfo m;
    if (n <= 0 || (a & 4095)) return -EINVAL;
    old = UP(old, 4096); n = UP(n, 4096);
    if (n == old) return a;
    if (n < old) { /* (the end alone: the allocation stays) */
        given(a, old, n);
        if (K(VirtualQuery, a, L(&m), sizeof m) && m.type != MAPPED) { if (m.aprot == 1) __w_munmap((char *)a + n, old - n); else K(VirtualFree, a + n, old - n, 0x4000); }
        return a;
    }
    /* in place: what is reserved behind it, or free */
    if (K(VirtualQuery, a + old, L(&m), sizeof m)) {
        long at = a + old, need = n - old;
        const char *ab = m.abase;
        if (m.state == RESERVE && K(VirtualQuery, a, L(&m), sizeof m) && m.abase == ab && m.aprot == 4) {
            K(VirtualQuery, at, L(&m), sizeof m);
            const long k = L(m.size) < need ? L(m.size) : need;
            if (K(VirtualAlloc, at, k, COMMIT, 4)) at += k, need -= k;
        }
        if (!need) { given(a, old, n); return a; }
        /* (what follows is an allocation of its own: munmap goes through as many as there are) */
        if (!(at & 65535) && ab && is_free((char *)at, UP(need, 65536)) && K(VirtualAlloc, at, UP(need, 65536), RESERVE, 4)) {
            if (K(VirtualAlloc, at, need, COMMIT, 4)) return a;
            K(VirtualFree, at, 0, 0x8000);
        }
    }
    if (!(fl & 1)) return -ENOMEM;
    /* moved, with room to grow: a block that grew once grows again */
    const long room = grow(n);
    long p = reserve(room, RESERVE, 4);
    if (!p) p = reserve(UP(n, 65536), RESERVE, 4);
    if (!p) return -ENOMEM;
    if (!K(VirtualAlloc, p, n, COMMIT, 4)) { K(VirtualFree, p, 0, 0x8000); return -ENOMEM; }
    memcpy((void *)p, (void *)a, (size_t)old);
    __w_munmap((char *)a, old);
    return p;
}

long __w_madvise(char *a, long n, long what)
{
    if (what != 4 || (L(a) & 4095)) return 0;
    /* MADV_DONTNEED: private memory reads as zero again */
    struct minfo m;
    n = UP(n, 4096);
    while (n > 0) {
        if (!K(VirtualQuery, L(a), L(&m), sizeof m) || m.state == FREE) return -ENOMEM;
        long k = L(m.size) - (a - m.base);
        if (k > n) k = n;
        if (m.state == COMMIT && m.type == 0x20000) {
            K(VirtualFree, L(a), k, 0x4000);
            if (!K(VirtualAlloc, L(a), k, COMMIT, m.prot)) return -ENOMEM;
        }
        a += k; n -= k;
    }
    return 0;
}

/* ---- blocks of 32 bytes to 32 KB in powers of two; the size is kept in front ---- */
static void *freeb[12];
static char *cur, *cur_end;
void *__w_alloc(size_t n)
{
    int c = 0;
    char *p;
    n += 16;
    while (c < 11 && (32ul << c) < n) c++;
    if (c == 11) {
        const long r = __w_mmap(0, L(n), 3, 0x22, -1, 0);
        if (r < 0 && r > -4096) return 0;
        *(long *)r = -L(n);
        return (char *)r + 16;
    }
    __lock(&alock);
    if ((p = freeb[c])) freeb[c] = *(void **)(p + 16);
    else {
        if (cur_end - cur < 32L << c) {
            const long r = __w_mmap(0, 1 << 18, 3, 0x22, -1, 0);
            if (r < 0 && r > -4096) { __unlock(&alock); return 0; }
            cur = (char *)r; cur_end = cur + (1 << 18);
        }
        p = cur; cur += 32L << c;
    }
    __unlock(&alock);
    memset(p, 0, 32ul << c);
    *(long *)p = c;
    return p + 16;
}
void __w_free(void *b)
{
    if (!b) return;
    char *p = (char *)b - 16;
    const long c = *(long *)p;
    if (c < 0) { __w_munmap(p, -c); return; }
    __lock(&alock);
    *(void **)(p + 16) = freeb[c]; freeb[c] = p;
    __unlock(&alock);
}

/* ---- fork ---- */
static int pull(long parent, char *p, long n)
{
    long did = 0;
    return (int)K(ReadProcessMemory, parent, L(p), L(p), n, L(&did)) && did == n;
}
/* sp: the forking thread's stack pointer; its stack below that, down to stack_lo, need not be copied */
int __w_fork_memory(long parent, char *sp, char *stack_lo)
{
    struct minfo m;
    char *a = (char *)ARENA_LO;
    sp = (char *)(L(sp) & ~4095L);
    while (a < (char *)ARENA_HI) {
        if (!K(VirtualQueryEx, parent, L(a), L(&m), sizeof m)) break;
        char *e = m.base + m.size;
        if (m.state == FREE || m.type == MAPPED) { a = e; continue; }
        if (m.base == m.abase) {
            struct minfo q;
            char *t = e;
            while (K(VirtualQueryEx, parent, L(t), L(&q), sizeof q) && q.state != FREE && q.abase == m.abase) t = q.base + q.size;
            if (K(VirtualAlloc, L(m.abase), t - m.abase, RESERVE, m.aprot) != L(m.abase)) return 0;
        }
        if (m.state == COMMIT) {
            U4 old;
            if (!K(VirtualAlloc, L(m.base), m.size, COMMIT, 4)) return 0;
            if (!(m.prot & 0x101)) {
                char *from = m.base;
                if (stack_lo >= m.base && stack_lo < e && sp >= stack_lo && sp < e) {
                    if (stack_lo > from && !pull(parent, from, stack_lo - from)) return 0;
                    from = sp;
                }
                if (!pull(parent, from, e - from)) return 0;
            }
            if (m.prot != 4) K(VirtualProtect, L(m.base), m.size, m.prot, L(&old));
        }
        a = e;
    }
    return 1;
}
int __w_fork_maps(long parent)
{
    rlock = alock = 0;
    for (int i = 0; i < nregion; i++) {
        struct region *r = &regions[i];
        struct minfo m;
        if (!r->base || !r->section) continue;
        if (K(MapViewOfFile3, r->section, -1, L(r->base), r->off, r->asked, 0, r->prot, 0, 0) != L(r->base)) return 0;
        for (char *a = r->base; a < r->base + r->size && K(VirtualQueryEx, parent, L(a), L(&m), sizeof m); a = m.base + m.size) {
            U4 old;
            if (m.state != COMMIT) break;
            if (r->prot == 8 && m.prot == 4 && !pull(parent, m.base, L(m.size))) return 0; /* the pages written to are private */
            if (m.prot != r->prot && m.prot != 4) K(VirtualProtect, L(m.base), m.size, m.prot, L(&old));
        }
    }
    return 1;
}
/* a section another process made, and the section of a mapping, to hand on */
long __w_section_map(long section, long n) { return map_section(section, 0, n, 0, 4, 1, 0); }
long __w_section_of(const void *a)
{
    __lock(&rlock);
    const struct region *r = region_at(a);
    const long s = r ? r->section : 0;
    __unlock(&rlock);
    return s;
}
void __w_maps_handles(void (*f)(long h, void *), void *ctx)
{
    for (int i = 0; i < nregion; i++) if (regions[i].base && regions[i].section) f(regions[i].section, ctx);
}

/* A stack's overflow: Windows tells of it (0xC00000FD) when a guard page is met near the beginning of what the thread's
   block calls its reservation, and gives the pages kept back to the handler. */
void __w_zone(char *lo)
{
    U4 old;
    K(VirtualFree, L(lo - ZONE), ZONE, 0x4000); /* MEM_DECOMMIT */
    K(VirtualAlloc, L(lo - 4096), 4096, 0x1000, 0x104);
    K(VirtualProtect, L(lo - 4096), 4096, 0x104, L(&old));
}

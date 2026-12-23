/* tests/fakecard.c - see fakecard.h. The registers, the FSP and the GSP of a GB20x as far as gsp.c (or tinygrad:
   tests/gsp_tinygrad.py) deals with them. It is as strict as it can be: it reads only memory that it was given, by the
   addresses it was told, and it complains of whatever a card would trip over. Its clock is its own, so that waiting costs
   nothing. The log has what it was told, in an order and in words that do not depend on who told it or where that was. */
#define _GNU_SOURCE
#include "fakecard.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

typedef gsp_u8 u8;
typedef gsp_u32 u32;
typedef gsp_u64 u64;
enum { PG = 4096, N = 1 << 17, ALL = N + (1 << 20) /* those from N on: lent (4 GB) */, FIRST = 0x500000 /* the first page's number: beyond 4 GB */, SLOTS = 63, OUT = 4096, KNOW = 1 << 18, MOST = 256 };

struct rec { u32 fn, result, n; u8 *p; };
struct chan;
struct fake {
    u32 mb, fault, running, slow, late, scatter, dev;
    int bad, resets, master, up, nobj;
    u64 us;
    FILE *log;
    u8 first[N];                /* what it was given before the firmware was up */
    char *page[ALL];             /* by number, from FIRST: the lower half here and there, the upper half in order */
    u32 low, high, lent;
    char said[400];
    int looks;                  /* until the next thing happens */
    int hold;                   /* and until the GSP is let go */
    int wpr2, halted;
    u32 box[2];
    /* the FSP */
    u32 emem[256], ememc, qhead, qtail, mhead, mtail;
    int locked;                 /* 2: the FSP has the GSP; 1: the FMC; 0: started, or not at all */
    u64 args;
    u32 small_heap, system;
    /* the GSP */
    u64 list[256];
    u32 nlist, cmd_at, stat_at, cmd_read, cmd_seq, stat_seq, stat_write;
    u64 whole[1 << 17];         /* a message as it comes together */
    u32 fn, have;
    struct rec out[OUT];
    u32 oh, ot;
    struct { u32 client, handle, parent, cls, flags; } obj[4096];
    u32 seqreg[4];
    /* the memory, and the page tables in it: where the first is; the entry that is the firmware's own; and which entries
       the card remembers, by where they are */
    char *vram;
    int fd;                     /* (a file, so that a part of it can be at another place, too) */
    u32 window, regions;
    int full, npages;
    u64 root, own, own_at, know_at[KNOW], know[KNOW];
    /* the channels (fakechan.h): the buffers that all of them have, the code of the program it knows, what was done */
    struct chan *ch;
    int golden, dry, dry_mb, strict, calls, many, stops, launches, copies, waits, bells;
    u32 root_of;
    u64 common[12];
    struct { const void *code; size_t size; int kind; } prog[8];
    int nprog;
    u32 (*run)(void *arg, const struct fake_launch *l, u64 *at);
    void *run_arg;
    struct run { u64 va, at, size, page, kind; } *here, *next; /* (fake_mirror: what is in this process; and what will be) */
    int nhere, nnext, room, mirror_room, listing, mirrored;
    u64 time;
    int moved;
    size_t mapped;
    int rooted, nknow, busy, forgot; /* (rooted: it was told of tables; the first may be at 0) */
    /* the address spaces that it was told of; root, rooted and root_of: the one that is looked at now (use) */
    struct { u32 client; u64 root; } space[MOST];
    int nspace, nch, most, freed;
    u64 mirror_root;
    char *(*foreign)(u64 page); /* the pages from FIRST + ALL on: other processes' */
};

static void complain(struct fake *f, const char *t, ...)
{
    va_list a;
    f->bad++;
    va_start(a, t);
    printf("FAIL the card: "), vprintf(t, a), printf("\n");
    va_end(a);
}
static void note(struct fake *f, const char *t, ...)
{
    va_list a;
    if (!f->log) return;
    va_start(a, t), vfprintf(f->log, t, a), va_end(a);
    fputc('\n', f->log), fflush(f->log);
}
static u64 fnv(u64 h, const void *p, size_t n)
{
    for (const u8 *c = p; n--; c++) h = (h ^ *c) * 0x100000001b3ull;
    return h;
}
#define MSG ((u8 *)f->whole)
#define FNV 0xcbf29ce484222325ull

/* ---- memory ---- */
void *fake_dma(struct fake *f, size_t n, int together, u64 *page)
{
    size_t k = (n + PG - 1) / PG;
    if (f->full && f->npages + (int)k > f->full) return 0;
    f->npages += (int)k;
    char *p = aligned_alloc(PG, k * PG);
    if (!p) return 0;
    memset(p, 0, k * PG);
    if (together || !f->scatter) f->high += 3; /* (nothing is behind the end of a piece) */
    for (size_t i = 0; i < k; i++) {
        u32 at = together || !f->scatter ? N / 2 + f->high++ : (f->low++ * 40503u + 77) % (N / 2);
        if (at >= N || f->page[at]) return complain(f, "no room for %zu pages", k), (void *)0;
        f->first[at] = !f->up, f->page[at] = p + i * PG, page[i] = (u64)(FIRST + at) * PG;
    }
    return p;
}
static void dma_free(void *at, void *p, size_t n)
{
    struct fake *f = at;
    int first = 0;
    for (int i = 0; i < N; i++)
        if (f->page[i] >= (char *)p && f->page[i] < (char *)p + n) f->page[i] = 0, first |= f->first[i], f->npages--;
    if (f->master && first) complain(f, "memory is taken away while the card may use it");
    for (int i = 0; f->master && f->nknow && i < KNOW; i++) { /* what it was given later: does it remember where that was? */
        u64 e = f->know[i], at = (e & GSP_ENTRY_AT) / PG - FIRST;
        if (f->know_at[i] && (e & 7) == 5 && at < ALL && !f->page[at]) { complain(f, "memory is taken away that it remembers"); break; }
    }
    free(p);
}
/* memory of the caller's: at an address as far from a multiple of 2 MB as the CPU's, as gsp_vfio.c does it */
static int lend(void *at, void *q, size_t n, u64 *page, char *why)
{
    struct fake *f = at;
    size_t k = n / PG, past = n >= 2 << 20 ? (size_t)q / PG % 512 : 0;
    if (((size_t)q | n) % PG) complain(f, "it is lent %zu bytes at %p", n, q);
    if (f->full && f->npages + (int)k > f->full) return snprintf(why, 256, "none"), -1;
    for (u32 round = 0, i = f->lent; round < 2; i = 0, round++)
        for (i = n >= 2 << 20 ? ((i + 511) & ~511u) + (u32)past : i; N + i + k < ALL; i += n >= 2 << 20 ? 512 : 1) {
            size_t j = 0;
            while (j <= k && !f->page[N + i + j]) j++;
            if (j <= k) continue;
            for (j = 0; j < k; j++) f->page[N + i + j] = (char *)q + j * PG, page[j] = (u64)(FIRST + N + i + j) * PG;
            return f->npages += (int)k, f->lent = i + (u32)k + 1, 0; /* (nothing is behind its end) */
        }
    return snprintf(why, 256, "no addresses"), -1;
}
static void take_back(void *at, void *q, size_t n)
{
    struct fake *f = at;
    u32 i = N;
    while (i < ALL && f->page[i] != q) i++;
    if (i == ALL) { complain(f, "%p was not lent", q); return; }
    for (size_t j = 0; j < n / PG; j++) f->page[i + j] = 0, f->npages--;
    for (int j = 0; f->master && f->nknow && j < KNOW; j++) {
        u64 e = f->know[j], x = (e & GSP_ENTRY_AT) / PG - FIRST;
        if (f->know_at[j] && (e & 7) == 5 && x < ALL && !f->page[x]) { complain(f, "lent memory is taken back that it remembers"); break; }
    }
}
static int look(void *at, void *to, u64 off, size_t n)
{
    struct fake *f = at;
    if (off % PG || off + n > (u64)f->window << 20) return complain(f, "the CPU looks at 0x%llx", off), -1;
    void *p = mmap(to, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED_NOREPLACE, f->fd, (off_t)off);
    return p == to ? 0 : -1;
}
static char *mem(struct fake *f, u64 at)
{
    static char none[PG];
    u64 i = at / PG - FIRST;
    char *p;
    if (!f->master) return complain(f, "it may not reach memory (0x%llx)", at), memset(none, 0, PG), none;
    if (i >= ALL && f->foreign && (p = f->foreign(i - ALL))) return p + at % PG;
    if (i >= ALL || !f->page[i]) return complain(f, "there is no memory at 0x%llx", at), memset(none, 0, PG), none;
    return f->page[i] + at % PG;
}
void *fake_at(struct fake *f, u64 at) { return mem(f, at); }
static void get(struct fake *f, u64 at, void *p, size_t n) /* (one after the other, as the card sees it) */
{
    for (size_t k; n; n -= k, at += k, p = (char *)p + k) {
        k = PG - at % PG < n ? PG - at % PG : n;
        memcpy(p, mem(f, at), k);
    }
}
static u64 hash(struct fake *f, u64 at, u64 n)
{
    u8 t[PG];
    u64 h = FNV;
    if (n > 1u << 28) return complain(f, "%llu bytes", n), 0;
    for (u64 k; n; n -= k, at += k) k = n < PG ? n : PG, get(f, at, t, k), h = fnv(h, t, k);
    return h;
}
/* the 8-byte words of p that are not 0, but for those that are addresses (skip: offsets, ended by -1) */
static void words(struct fake *f, const char *name, const void *p, size_t n, const int *skip)
{
    for (size_t i = 0; i < n; i += 8) {
        u64 v = 0;
        int no = 0;
        memcpy(&v, (const char *)p + i, n - i < 8 ? n - i : 8);
        for (const int *s = skip; s && *s >= 0; s++) no |= (size_t)*s == i;
        if (!no && v) note(f, "%s+0x%zx = 0x%llx", name, i, v);
    }
}
static u32 sum(const void *p, size_t n)
{
    u64 s = 0, v;
    for (size_t i = 0; i < n; i += 8) v = 0, memcpy(&v, (const char *)p + i, n - i < 8 ? n - i : 8), s ^= v;
    return (u32)(s >> 32) ^ (u32)s;
}

/* ---- the page tables ---- */
static int parts(struct fake *f, struct gsp_fb_region *r) /* the memory as the firmware shares it out; how many */
{
    const u64 M = 1 << 20, end = f->mb - 300;
    int n = 0;
    if (f->regions) {
        r[n].base = 0x1234, r[n++].limit = 1024 * M - 1;
        r[n].base = 1024 * M, r[n].protected_ = 1, r[n++].limit = 1536 * M - 1;
        r[n].base = 1536 * M;
    }
    r[n++].limit = end * M - 1 - (f->regions ? 5000 : 0);
    r[n].base = end * M, r[n].limit = f->mb * M - 1, r[n++].reserved = 300 * M;
    if (f->fault == FAKE_ODD_REGIONS) r[n].base = 512 * M, r[n++].limit = 700 * M - 1;
    return n;
}
/* what an entry of each level covers, and how many there are; in level 4 of 16 bytes */
static const struct { int shift, n; } level[7] = {{56, 2}, {47, 512}, {38, 512}, {29, 512}, {21, 256}, {16, 32}, {12, 512}};
static u64 *entry(struct fake *f, u64 at)
{
    static u64 none;
    if (at % 8 || at + 8 > (u64)f->window << 20) return complain(f, "a table at 0x%llx, where the CPU does not see it", at), none = 0, &none;
    return (u64 *)(f->vram + at);
}
static u64 know(struct fake *f, u64 at) /* the entry as the card remembers it, from when it first looked */
{
    u32 i = (u32)(at / 8 * 0x9e3779b1u) % KNOW;
    u64 now = *entry(f, at);
    while (f->know_at[i] && f->know_at[i] != at + 1) i = (i + 1) % KNOW;
    if (!f->know_at[i]) {
        if (++f->nknow > KNOW / 2) return complain(f, "too much to remember"), 0;
        f->know_at[i] = at + 1, f->know[i] = now;
    }
    if (f->know[i] != now) complain(f, "it remembers 0x%llx of 0x%llx, where now 0x%llx is", f->know[i], at, now);
    return f->know[i];
}
static void forget(struct fake *f) { memset(f->know_at, 0, sizeof f->know_at), f->nknow = 0, f->forgot++; }
static int space(struct fake *f, u32 client)
{
    int i = f->nspace;
    while (i-- && f->space[i].client != client) {}
    return i;
}
static void use(struct fake *f, u32 client) /* look at its addresses from now on, if it has any */
{
    int i = space(f, client);
    if (i >= 0) f->rooted = 1, f->root_of = client, f->root = f->space[i].root;
}
static u64 table(struct fake *f, u64 e) /* where the table is that the entry is for; 0: there is none */
{
    if (!e) return 0;
    if ((e & 0xfff) != 0x12 || e >> 52) return complain(f, "0x%llx is no entry for a table in the card's memory", e), 0;
    return e & GSP_ENTRY_AT;
}
static u64 page(struct fake *f, u64 e, int l, u64 va, int *host, u64 *size)
{
    struct gsp_fb_region r[8] = {{0}};
    u64 at = e & GSP_ENTRY_AT, n = *size = 1ull << level[l].shift;
    int ours = *host = (e & 0xfff) == 0x60d;
    if (e >> 52 || ((e & 0xfff) != 0x601 && !*host)) return complain(f, "0x%llx is no entry for a page", e), ~0ull;
    if (at & (n - 1)) complain(f, "a page of 0x%llx at 0x%llx", n, at);
    for (int i = ours ? 0 : parts(f, r) - 1; !ours && i >= 0; i--) ours = !r[i].reserved && !r[i].protected_ && at >= r[i].base && at + n - 1 <= r[i].limit;
    if (!ours) complain(f, "0x%llx is not memory for us", at);
    return at + (va & (n - 1));
}
u64 fake_look(struct fake *f, u64 va, int *host, u64 *size)
{
    u64 at = f->root, e;
    *host = 0, *size = 0;
    if (!f->rooted) return complain(f, "it has no page tables"), ~0ull;
    if (va >> 57) return complain(f, "0x%llx has more than 57 bits", va), ~0ull;
    for (int l = 0; ; l++) {
        u64 i = va >> level[l].shift & (u64)(level[l].n - 1);
        if (l == 4) { /* two halves: a table of 64 KB pages, or a page of 2 MB; and a table of 4 KB pages */
            u64 small = know(f, at + 16 * i + 8);
            e = know(f, at + 16 * i);
            if (e & 1) {
                if (small) complain(f, "a page of 2 MB and a table at 0x%llx", va);
                return page(f, e, 4, va, host, size);
            }
            u64 big = table(f, e), t = table(f, small), b = big ? know(f, big + 8 * (va >> 16 & 31)) : 0, s = t ? know(f, t + 8 * (va >> 12 & 511)) : 0;
            if (b && s) complain(f, "0x%llx is mapped twice", va);
            return b ? page(f, b, 5, va, host, size) : s ? page(f, s, 6, va, host, size) : ~0ull;
        }
        e = know(f, at + 8 * i);
        if (e & 1) {
            if (l < 3) return complain(f, "a page of 0x%llx", 1ull << level[l].shift), ~0ull;
            return page(f, e, l, va, host, size);
        }
        if (at + 8 * i == f->own_at || !(at = table(f, e))) return ~0ull;
    }
}
/* All of them from the first on: the pages, neighbours together, into the log */
static void listed(struct fake *f, struct run *r)
{
    if (!f->listing) { note(f, "pages of 0x%llx at 0x%llx: 0x%llx, for 0x%llx, as 0x%llx", r->page, r->va, r->at, r->size, r->kind); return; }
    if ((r->kind & 0xfff) == 0x60d) return; /* the computer's */
    struct run *last = f->nnext ? &f->next[f->nnext - 1] : 0;
    if (last && last->va + last->size == r->va && last->at + last->size == r->at) { last->size += r->size; return; }
    if (f->nnext == f->room && !(f->next = realloc(f->next, (size_t)(f->room = 2 * f->room + 64) * sizeof *f->next))) perror("the list of pages"), exit(2);
    f->next[f->nnext++] = *r;
}
static void run(struct fake *f, struct run *r, u64 va, u64 e, int l)
{
    u64 n = 1ull << level[l].shift;
    if (r->size && (!e || va != r->va + r->size || n != r->page || (e & ~GSP_ENTRY_AT) != r->kind || (e & GSP_ENTRY_AT) != r->at + r->size))
        listed(f, r), r->size = 0;
    if (!e) return;
    if (!r->size) r->va = va, r->at = e & GSP_ENTRY_AT, r->page = n, r->kind = e & ~GSP_ENTRY_AT;
    r->size += n;
}
static int walk(struct fake *f, u64 at, int l, u64 va, struct run *r)
{
    int n = 1, used = 0;
    if (!at && l) return 0;
    for (int i = 0; i < (l == 4 ? 256 : 512); i++) {
        u64 a = va + ((u64)i << level[l].shift), w = at + (l == 4 ? 16u : 8u) * (u64)i, e = *entry(f, w), s = l == 4 ? *entry(f, w + 8) : 0;
        if (!e && !s) continue;
        used++;
        if (i >= level[l].n) { complain(f, "0x%llx behind the end of a table of level %d", e, l); break; }
        if (w == f->own_at) continue;
        if (e & 1 || l > 4) run(f, r, a, e, l);
        else n += walk(f, table(f, e), l + 1, a, r);
        n += s && !(e & 1) ? walk(f, table(f, s), 6, a, r) : 0;
    }
    if (l && !used) complain(f, "an empty table of level %d for 0x%llx", l, va);
    return n;
}
int fake_tables(struct fake *f)
{
    struct run r = {0};
    int n = f->rooted && !f->nspace ? walk(f, f->root, 0, 0, &r) : 0;
    for (int i = 0; i < f->nspace; i++) n += walk(f, f->space[i].root, 0, 0, &r), run(f, &r, 0, 0, 0);
    if (f->own_at != 1 && *entry(f, f->own_at) != f->own) complain(f, "the firmware's own entry is gone: 0x%llx", *entry(f, f->own_at));
    run(f, &r, 0, 0, 0);
    return n;
}
static int same(struct run *a, struct run *b) { return a->va == b->va && a->at == b->at && a->size == b->size; }
static int is_there(struct fake *f, u64 va, u64 at) /* the byte at va is the card's at that place (somebody may look at it there) */
{
    volatile char *here = (char *)(size_t)va, *there = f->vram + at;
    unsigned char in[1];
    if (mincore((void *)(size_t)(va & ~(u64)(PG - 1)), PG, in)) return 0;
    char was = *there;
    *there = (char)~was;
    int is = *here == (char)~was;
    *there = was;
    return is && *here == was;
}
static struct fake *mirrors; /* (each card has addresses of its own: one at a time) */
static void unmirror(struct fake *f)
{
    for (int i = 0; i < f->nhere; i++) if (f->here[i].kind) munmap((void *)(size_t)f->here[i].va, f->here[i].size);
    f->nhere = f->mirrored = 0;
    if (mirrors == f) mirrors = 0;
}
void fake_mirror(struct fake *f)
{
    if (mirrors != f && mirrors) unmirror(mirrors);
    mirrors = f;
    struct run r = {0}, *old = f->here;
    int i = 0, j = 0, n = f->nhere;
    if (f->mirrored == f->forgot + 1 && f->mirror_root == f->root) return; /* (nothing changed that the card knows of) */
    f->mirrored = f->forgot + 1, f->mirror_root = f->root, f->listing = 1, f->nnext = 0;
    if (f->rooted) walk(f, f->root, 0, 0, &r);
    run(f, &r, 0, 0, 0), f->listing = 0;
    for (int k = 0; k < n; k++) { /* (both are in the order of their addresses) */
        while (i < f->nnext && f->next[i].va < old[k].va) i++;
        if (old[k].kind && !(i < f->nnext && same(&f->next[i], &old[k]))) munmap((void *)(size_t)old[k].va, old[k].size);
    }
    for (int k = 0; k < f->nnext; k++) { /* kind: it is there because of us */
        struct run *p = &f->next[k];
        while (j < n && old[j].va < p->va) j++;
        if (j < n && same(&old[j], p) && (old[j].kind || is_there(f, p->va, p->at))) { p->kind = old[j].kind; continue; }
        void *at = (void *)(size_t)p->va;
        void *q = mmap(at, p->size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE | MAP_FIXED_NOREPLACE, f->fd, (off_t)p->at);
        p->kind = q == at;
        if (q == at) continue;
        if (q != MAP_FAILED) munmap(q, p->size);
        /* somebody looks at a part of it: around that */
        for (u64 o = 0, k; o < p->size; o += k) {
            k = PG;
            if (is_there(f, p->va + o, p->at + o)) continue;
            q = mmap((char *)at + o, PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE | MAP_FIXED_NOREPLACE, f->fd, (off_t)(p->at + o));
            if (q == (char *)at + o) continue;
            if (q != MAP_FAILED) munmap(q, PG);
            complain(f, "0x%llx is the card's, and something else in this process", p->va + o);
            break;
        }
    }
    f->here = f->next, f->nhere = f->nnext, f->next = old, f->nnext = 0;
    int t = f->room; f->room = f->mirror_room, f->mirror_room = t;
}
void fake_foreign(struct fake *f, char *(*page)(u64 n)) { f->foreign = page; }
u64 fake_foreign_at(void) { return (u64)(FIRST + ALL) * PG; }
void fake_away(struct fake *f, u64 at, u64 n) /* these pages of another process are gone: does it remember them? */
{
    for (int i = 0; f->master && f->nknow && i < KNOW; i++) {
        u64 e = f->know[i], x = e & GSP_ENTRY_AT;
        if (f->know_at[i] && (e & 0xfff) == 0x60d && x >= at && x < at + n) { complain(f, "a client's memory is taken away that it remembers"); return; }
    }
}
int fake_file(struct fake *f) { return f->fd; }
void fake_runner(struct fake *f, u32 (*fn)(void *arg, const struct fake_launch *l, u64 *at), void *arg) { f->run = fn, f->run_arg = arg; }
void *fake_window(struct fake *f)
{
    size_t n = f->mapped = (size_t)f->mb << 20; /* (all of it: the engines see it) */
    if (f->vram) return f->vram;
    if ((f->fd = memfd_create("the card's memory", MFD_CLOEXEC)) < 0 || ftruncate(f->fd, (off_t)n)
        || (f->vram = mmap(0, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, f->fd, 0)) == MAP_FAILED) perror("the card's memory"), exit(2);
    memset(f->vram, 0xa5, n < 16 << 20 ? n : 16 << 20); /* (what somebody left there) */
    return f->vram;
}
/* The address space that the firmware manages, with our tables above its part of the addresses */
static u32 share(struct fake *f, struct gsp_levels *p)
{
    static const u32 bytes[] = {16, PG, PG, PG};
    static const int at[] = {40, 64, 88, 112, 136, 160, -1};
    u64 t = p->level[0].at;
    words(f, "levels", p, sizeof *p, at);
    if (p->n < 3 || p->n > 4 || p->page != 512 << 20 || p->last != p->first + p->page - 1 || p->first % p->page) return 0x1f; /* an invalid argument */
    for (u32 i = 0; i < p->n; i++) {
        const struct gsp_level *l = &p->level[i];
        if (l->at != t || l->size != bytes[i] || l->aperture != 1 || l->shift != level[i].shift) complain(f, "level %u at 0x%llx, not 0x%llx (%llu bytes, %u, %u)", i, l->at, t, l->size, l->aperture, l->shift);
        u64 e = *entry(f, t + 8 * (p->first >> level[i].shift & (u64)(level[i].n - 1)));
        if (i < 3) t = table(f, e);
        else if (e) complain(f, "the firmware's part of the addresses is not free");
        else f->root = f->rooted ? f->root : p->level[0].at, f->own_at = t + 8 * (p->first >> 29 & 511), *entry(f, f->own_at) = f->own = ((u64)(f->mb - 200) << 20) | 0x12;
    }
    return 0;
}

/* ---- the GSP's firmware ---- */
static char *shared(struct fake *f, u32 off)
{
    static char none[PG];
    if (off / PG >= f->nlist) return complain(f, "0x%x is not in the queues", off), none;
    return mem(f, f->list[off / PG]) + off % PG;
}
static void say(struct fake *f, u32 fn, u32 result, const void *p, u32 n) /* a message, to go out when there is time */
{
    const u32 most = 16 * PG - 0x50;
    u32 k = 0;
    do {
        u32 m = n - k < most ? n - k : most;
        struct rec *r = &f->out[f->ot++ % OUT];
        if (f->ot - f->oh > OUT) complain(f, "too much to say");
        r->fn = k ? RPC_CONTINUED : fn, r->result = result, r->n = m, r->p = malloc(m + 1), memcpy(r->p, (const char *)p + k, m);
        k += m;
    } while (k < n);
}
static int go(struct fake *f) /* the next record into the queue; 0: there is none, or no room */
{
    static u8 t[16 * PG];
    if (f->oh == f->ot || !f->up) return 0;
    struct rec *r = &f->out[f->oh % OUT];
    struct gsp_elem *e = (struct gsp_elem *)t;
    struct gsp_rpc *h = (struct gsp_rpc *)(e + 1);
    u32 count = (0x50 + r->n + PG - 1) / PG, read, rx = ((struct gsp_queue *)shared(f, f->cmd_at))->rx_at;
    memcpy(&read, shared(f, f->cmd_at + rx), 4);
    if (read >= SLOTS) return complain(f, "it has read until %u", read), 0;
    if ((read + SLOTS - f->stat_write - 1) % SLOTS < count) return 0;
    memset(t, f->late ? 0xa5 : 0, sizeof t), memset(t, 0, (0x50 + r->n + 7) / 8 * 8), memcpy(h + 1, r->p, r->n);
    h->version = 3 << 24, h->sig = GSP_RPC_SIG, h->length = 0x20 + r->n, h->fn = r->fn, h->result = h->result2 = r->result;
    e->count = count, e->seq = f->stat_seq++;
    if (f->fault == FAKE_BAD_COUNT) e->count = count = 20;
    if (f->fault == FAKE_BAD_SEQ) e->seq += 2;
    e->sum = sum(t, 0x50 + r->n) ^ (f->fault == FAKE_BAD_SUM);
    for (u32 i = 0; i < count; i++) memcpy(shared(f, f->stat_at + PG + (f->stat_write + i) % SLOTS * PG), t + i % 16 * PG, PG);
    f->stat_write = (f->stat_write + count) % SLOTS;
    __sync_synchronize();
    memcpy(shared(f, f->stat_at) + offsetof(struct gsp_queue, write), &f->stat_write, 4);
    free(r->p), r->p = 0, f->oh++;
    return 1;
}
static int find(struct fake *f, u32 client, u32 handle)
{
    for (int i = 0; i < f->nobj; i++)
        if (f->obj[i].client == client && f->obj[i].handle == handle) return i;
    return -1;
}
#include "fakechan.h"
static void answer(struct fake *f)
{
    u8 *m = MSG;
    u32 result = 0;
    char t[200];
    if (f->late) { /* others first: one that does not concern us, that barely needs a second page, and an error */
        static u8 junk[PG];
        say(f, 0x1020, 0, junk, PG - 0x50 + 1);
        memset(junk, 0, 12 + 256), junk[0] = 31, junk[8] = 5, strcpy((char *)junk + 12, "a page is missing");
        say(f, EV_ERROR_LOG, 0, junk, 12 + 256 + 4), memset(junk, 0, sizeof junk);
    }
    if (f->fault == FAKE_CALL_SILENT && f->fn != RPC_STATIC_INFO) return;
    if (f->fn == RPC_ALLOC) {
        struct gsp_alloc *a = (struct gsp_alloc *)m;
        note(f, "alloc client 0x%x parent 0x%x object 0x%x class 0x%x flags 0x%x, %u bytes", a->client, a->parent, a->object, a->cls, a->flags, a->size);
        if (a->cls != 0xca6f) snprintf(t, sizeof t, "class 0x%x", a->cls), words(f, t, a + 1, a->size, 0);
        if (a->cls && find(f, a->client, a->parent) < 0) a->status = 0x57; /* object not found */
        else if (a->cls && (a->status = new_object(f, a))) {}
        else if (f->nobj == f->most) a->status = 0x1a;
        else f->obj[f->nobj].cls = a->cls, f->obj[f->nobj].flags = a->cls == 0x90f1 ? ((struct gsp_vaspace *)(a + 1))->flags : 0, f->obj[f->nobj].client = a->client, f->obj[f->nobj].parent = a->parent, f->obj[f->nobj++].handle = a->cls ? a->object : a->client;
    } else if (f->fn == RPC_CONTROL) {
        struct gsp_control *c = (struct gsp_control *)m;
        u32 *p = (u32 *)(c + 1);
        note(f, "control client 0x%x object 0x%x cmd 0x%x flags 0x%x, %u bytes", c->client, c->object, c->cmd, c->flags, c->size);
        snprintf(t, sizeof t, "cmd 0x%x", c->cmd);
        if (c->cmd != GSP_COPY_SERVER_RESERVED_PDES && c->cmd != GSP_PROMOTE_CTX) words(f, t, p, c->size < 4000 ? c->size : 4000, 0);
        int o = find(f, c->client, c->object);
        long k = o < 0 ? 0 : channels_control(f, c, f->obj[o].cls);
        if (o < 0) c->status = 0x57;
        else if (k >= 0) c->status = (u32)k;
        else if (c->cmd == GSP_COPY_SERVER_RESERVED_PDES && f->obj[o].cls == 0x90f1 && c->size == sizeof(struct gsp_levels)) c->status = share(f, (struct gsp_levels *)p);
        else if (c->cmd == GSP_UNSET_PAGE_DIRECTORY && f->obj[o].cls == 0x80 && c->size == sizeof(struct gsp_unset_dir)) {
            int v = find(f, c->client, p[0]);
            int s = space(f, c->client);
            if (v < 0 || f->obj[v].cls != 0x90f1 || p[1] != 1 || s < 0) c->status = 0x40; /* not a state for that */
            for (int i = 0; i < f->nch; i++) if (f->ch[i].used && f->ch[i].client == c->client) c->status = 0x40;
            if (!c->status) f->space[s] = f->space[--f->nspace], f->rooted = 0;
        }
        else if (c->cmd == 0x2080fffe) for (u32 i = 0; i < c->size; i++) ((u8 *)p)[i] = (u8)(((u8 *)p)[i] + 1);
        else c->status = 0x56; /* not supported */
    } else if (f->fn == RPC_FREE) {
        struct gsp_free *r = (struct gsp_free *)m;
        int i = find(f, r->client, r->object);
        note(f, "free client 0x%x parent 0x%x object 0x%x", r->client, r->parent, r->object);
        if (i < 0) r->status = 0x57;
        else gone(f, r->client, r->object);
        if (f->calls) fake_log(f, 0);
    } else if (f->fn == RPC_STATIC_INFO) {
        struct gsp_static *s = (struct gsp_static *)m;
        note(f, "static info, %u bytes", f->have);
        for (u32 i = 0; i < f->have; i++) if (m[i]) { complain(f, "it wants to be told what it asks for"); break; }
        s->nregions = (u32)parts(f, s->region);
        s->fb_length = (u64)f->mb << 20, s->bus_width = 128, strcpy(s->name, "a card that is not there"), s->l2_size = 6 << 20, s->client = 0xc2000001;
    } else if (f->fn == RPC_SET_PAGE_DIRECTORY) {
        struct gsp_set_dir *d = (struct gsp_set_dir *)m;
        static const int at[] = {16, -1};
        int v = find(f, d->client, d->vaspace), o = find(f, d->client, d->device);
        note(f, "page tables"), words(f, "tables", d, sizeof *d, at);
        if (v < 0 || o < 0 || f->obj[v].cls != 0x90f1 || f->obj[o].cls != 0x80) result = 0x57;
        else if (d->entries != 2 || d->flags != 8 || d->pasid != ~0u || d->pasid2 != ~0u || d->subdevice != 1 || d->channel || d->pad || d->at % PG) result = 0x1f;
        else if (space(f, d->client) >= 0 || f->nspace == MOST) result = 0x40;
        else f->space[f->nspace].client = d->client, f->space[f->nspace++].root = d->at, use(f, d->client), fake_tables(f);
    } else if (f->fn == RPC_UNLOADING) {
        words(f, "unload", m, f->have, 0);
        if (f->fault == FAKE_NO_UNLOAD) return;
        if (f->fault != FAKE_NO_HALT) f->halted = 1, f->wpr2 = 0;
    } else {
        complain(f, "message %u is not known", f->fn);
        return;
    }
    if (f->fn == RPC_STATIC_INFO) for (int i = 0; i < 16; i++) ((struct gsp_static *)m)->gid[i] = (u8)(0xa0 + i);
    say(f, f->fn, f->fault == FAKE_NO_INFO ? 0x31 : result, m, f->have);
}
static u32 length(struct fake *f) /* how long the message is, by itself */
{
    u32 *p = (u32 *)MSG;
    if (f->fn == RPC_ALLOC) return f->have < 32 ? 32 : 32 + p[5];
    if (f->fn == RPC_CONTROL) return f->have < 24 ? 24 : 24 + p[4];
    if (f->fn == RPC_REGISTRY) return f->have < 4 ? 4 : p[0];
    return f->fn == RPC_STATIC_INFO ? sizeof(struct gsp_static) : f->fn == RPC_UNLOADING ? 8 : f->fn == RPC_FREE ? 16 : f->fn == RPC_SET_PAGE_DIRECTORY ? sizeof(struct gsp_set_dir) : f->have;
}
static void commands(struct fake *f, int most)
{
    static u8 t[16 * PG];
    struct gsp_elem *e = (struct gsp_elem *)t;
    struct gsp_rpc *h = (struct gsp_rpc *)(e + 1);
    if (!f->up || f->fault == FAKE_NEVER_READS) return;
    while (most--) {
        struct gsp_queue q;
        memcpy(&q, shared(f, f->cmd_at), sizeof q);
        if (q.write >= SLOTS) { complain(f, "it writes at %u", q.write); return; }
        u32 have = (q.write + SLOTS - f->cmd_read) % SLOTS;
        if (!have) return;
        memcpy(t, shared(f, f->cmd_at + PG + f->cmd_read * PG), PG);
        if (!e->count || e->count > 16 || e->count > have) { complain(f, "a record of %u pages where %u are", e->count, have); return; }
        for (u32 i = 1; i < e->count; i++) memcpy(t + i * PG, shared(f, f->cmd_at + PG + (f->cmd_read + i) % SLOTS * PG), PG);
        u32 n = h->length - 0x20;
        if (h->length < 0x20 || h->length > 16 * PG - 0x30) { complain(f, "a record of %u bytes", h->length); return; }
        if (e->count != (n + 0x50 + PG - 1) / PG) complain(f, "%u pages for %u bytes", e->count, n);
        if (e->seq != f->cmd_seq++) complain(f, "record %u where %u was due", e->seq, f->cmd_seq - 1);
        if (h->version != 3 << 24 || h->sig != GSP_RPC_SIG || h->result != ~0u || h->result2 != ~0u || h->seq || h->spare) complain(f, "an odd header (0x%x 0x%x)", h->version, h->sig);
        for (u32 i = 0x50 + n; i < e->count * PG; i++) if (t[i]) { complain(f, "something is left behind the message"); break; }
        if (sum(t, 0x50 + n)) complain(f, "its sum is wrong");
        for (int i = 0; i < 32; i++) if (e->auth[i]) { complain(f, "an odd element"); break; }
        if (h->fn == RPC_CONTINUED ? !f->have : f->have) complain(f, "message %u in the middle of another", h->fn);
        if (h->fn != RPC_CONTINUED) f->fn = h->fn;
        if (f->have + n > sizeof f->whole) { complain(f, "too long"); return; }
        memcpy(MSG + f->have, h + 1, n), f->have += n;
        f->cmd_read = (f->cmd_read + e->count) % SLOTS;
        memcpy(shared(f, f->stat_at + 32), &f->cmd_read, 4);
        if (f->have < length(f)) continue;
        if (f->have != length(f)) complain(f, "message %u has %u bytes, not %u", f->fn, f->have, length(f));
        if (f->fn == RPC_SYSTEM_INFO) {
            struct gsp_system *s = (struct gsp_system *)MSG;
            f->system = f->have;
            if (s->where != (1u << 8 | f->dev)) complain(f, "it is said to be at 0x%llx", s->where);
            note(f, "system info, %u bytes", f->have), words(f, "system", MSG, f->have, 0);
        } else if (f->fn == RPC_REGISTRY) {
            u32 *p = (u32 *)MSG;
            note(f, "registry, %u entries", p[1]);
            for (u32 i = 0; i < p[1] && 8 + 16 * i < f->have; i++) {
                u32 *x = p + 2 + 4 * i;
                if (x[0] >= f->have || !memchr(MSG + x[0], 0, f->have - x[0])) complain(f, "a name that is not there");
                else note(f, "registry %s = %u (type %u, %u bytes)", MSG + x[0], x[2], x[1] & 255, x[3]);
            }
        } else answer(f);
        f->have = 0;
    }
}
static void start(struct fake *f) /* What the FMC does, and the firmware after it: all by the addresses that it was given */
{
    struct gsp_fmc_args a;
    struct gsp_wpr w;
    struct gsp_region r;
    struct gsp_rm_args m = {0};
    static const int at_args[] = {offsetof(struct gsp_fmc_args, wpr) + 8, offsetof(struct gsp_fmc_args, libos) + 8, -1},
                     at_wpr[] = {offsetof(struct gsp_wpr, image), offsetof(struct gsp_wpr, boot), offsetof(struct gsp_wpr, sig), -1};
    f->locked = 0, f->box[0] = f->box[1] = 0;
    if (f->fault == FAKE_FMC_ERROR) { f->box[0] = 0x2c, f->locked = 1; return; }
    get(f, f->args, &a, sizeof a), words(f, "fmc args", &a, sizeof a, at_args);
    if (a.wpr.size != sizeof w) complain(f, "%u bytes about the image", a.wpr.size);
    get(f, a.wpr.at, &w, sizeof w), words(f, "wpr", &w, sizeof w, at_wpr);
    f->small_heap = (u32)w.small_heap;
    note(f, "signature %016llx, bootloader %016llx", hash(f, w.sig, w.sig_size), hash(f, w.boot, w.boot_size));
    u64 h = FNV, l[2][512] = {{0}}, n = (w.image_size + PG - 1) / PG, one = 0;
    get(f, w.image, &one, 8); /* the image: page i is in list i / 512, that one in list 0, and that in the first */
    if (n > 512 * 512) complain(f, "an image of %llu pages", n), n = 0;
    get(f, one, l[0], PG);
    for (u64 i = 0; i < n; i++) {
        if (i % 512 == 0) get(f, l[0][i / 512], l[1], PG);
        u8 t[PG];
        u64 k = w.image_size - i * PG < PG ? w.image_size - i * PG : PG;
        get(f, l[1][i % 512], t, PG), h = fnv(h, t, k);
    }
    note(f, "image %016llx", h);
    for (int i = 0; i < 64; i++) {
        get(f, a.libos.at + (u64)i * sizeof r, &r, sizeof r);
        if (!r.id) break;
        char name[9] = "";
        int k = 0;
        for (int b = 56; b >= 0; b -= 8) if (r.id >> b & 255) name[k++] = (char)(r.id >> b);
        note(f, "region %s, 0x%llx bytes, kind %u, in %u", name, r.size, r.kind, r.loc);
        if (!strcmp(name, "RMARGS")) { get(f, r.at, &m, sizeof m); continue; }
        u64 p[17];
        get(f, r.at, p, sizeof p);
        for (u64 j = 0; j < r.size; j += PG) mem(f, r.at + j);
        int listed = 0;
        for (int j = 0; j < 16; j++) listed += p[1 + j] == r.at + (u64)j * PG;
        note(f, "region %s lists %d of its pages", name, listed);
    }
    static const int at_rm[] = {offsetof(struct gsp_rm_args, pages), -1};
    words(f, "rm args", &m, sizeof m, at_rm);
    if (!m.pages || m.npages > 256) { complain(f, "%u pages of queues", m.npages); return; }
    f->nlist = m.npages, f->cmd_at = (u32)m.cmd_at, f->stat_at = (u32)m.stat_at;
    get(f, m.pages, f->list, m.npages * 8);
    if (f->list[0] != m.pages) complain(f, "the list of the queues' pages does not start with itself");
    struct gsp_queue q;
    memcpy(&q, shared(f, f->cmd_at), sizeof q);
    q.write = 0, words(f, "queue", &q, sizeof q, 0);
    f->wpr2 = 1, f->up = 1;
    if (f->fault == FAKE_NO_QUEUE) { f->up = 0, f->halted = 1; return; }
    if (f->fault == FAKE_ODD_QUEUE) q.msg_count--;
    q.flags = 1, q.rx_at = 32, f->cmd_read = f->cmd_seq = f->stat_seq = f->stat_write = 0;
    memcpy(shared(f, f->stat_at), &q, sizeof q);
    commands(f, SLOTS);
    /* the registers that it wants written: write, change some bits, wait for one, wait, keep */
    u32 list[] = {24, 14, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x9000, 0x1234, 1, 0x9000, 0xff00, 0x0ff0, 2, 0x9004, 1, 1, 1000, 7, 0, 0, 0, 0};
    list[23] = 3, list[24] = 30, list[25] = 4, list[26] = 0x9000;
    u32 full[28];
    memcpy(full, list, sizeof list), full[27] = 2, full[1] = 18;
    if (f->fault == FAKE_BAD_LIST) full[1] = 20;
    if (f->fault == FAKE_FALCON_STEP) full[25] = 5;
    say(f, EV_CPU_SEQUENCER, 0, full, sizeof full);
    if (f->fault != FAKE_NO_DONE) say(f, EV_INIT_DONE, f->fault == FAKE_DONE_BAD ? 0x40 : 0, "", 0);
}

/* what it does by itself while programs in other processes ring its doorbell (v: what they wrote, 0: nothing) */
void fake_rung(struct fake *f, u32 v)
{
    int known = !v;
    for (int i = 0; i < f->nch; i++) {
        struct chan *c = &f->ch[i];
        if (!c->used) continue;
        known |= c->id == (int)(v & 0xfff) && c->runlist == (v >> 16 & 127);
        if (v && c->on) c->reg[0][0x7fe] = 1; /* (one may have written over what another wrote: so all look) */
    }
    if (!known && !f->freed) complain(f, "the doorbell of channel %u of runlist %u", v & 0xfff, v >> 16 & 127);
    if (v) f->bells++;
    f->freed = 0;
    if (f->master) work(f), commands(f, SLOTS);
    while (go(f)) {}
}

/* ---- the FSP ---- */
static void packet(struct fake *f)
{
    struct gsp_cot c;
    u32 n = f->qtail / 4 + 1;
    note(f, "fsp packet of %u words, 0x%x 0x%x", n, f->emem[0], f->emem[1]);
    if (n < 2 + sizeof c / 4 || n > 256) { complain(f, "a packet of %u words", n); return; }
    memcpy(&c, f->emem + 2, sizeof c);
    for (u32 i = 2 + sizeof c / 4; i < n; i++) if (f->emem[i]) complain(f, "something behind the message");
    note(f, "cot version %u, %u bytes, frts 0x%llx + 0x%x and 0x%llx + 0x%x", c.version, c.size, (u64)c.frts[1] << 32 | c.frts[0], c.frts_size, (u64)c.frts_sys[1] << 32 | c.frts_sys[0], c.frts_sys_size);
    note(f, "cot hash %016llx key %016llx signature %016llx", fnv(FNV, c.hash, 48), fnv(FNV, c.key, 384), fnv(FNV, c.sig, 384));
    u64 fmc = (u64)c.fmc[1] << 32 | c.fmc[0];
    char t[PG], z[PG] = {0};
    u64 len = 0; /* (how long the FMC is, nobody says: until there is no more memory, without the zeros at the end) */
    for (u64 i = fmc / PG - FIRST; i < N && f->page[i]; i++) len += PG;
    if (!len) complain(f, "no program at 0x%llx", fmc);
    for (; len; len -= PG) { get(f, fmc + len - PG, t, PG); if (memcmp(t, z, PG)) break; }
    note(f, "fmc %016llx", hash(f, fmc, len));
    f->args = (u64)c.args[1] << 32 | c.args[0];
    f->box[0] = c.args[0], f->box[1] = c.args[1];
    /* its answer: a packet of the same kind */
    u32 r[5] = {3u << 30, 0x7e | 0x10de << 8 | NVDM_RESPONSE << 24, 1, NVDM_COT, f->fault == FAKE_FSP_REFUSES ? 0xa1 : 0};
    if (f->fault == FAKE_FSP_ODD) r[1] ^= 1;
    memcpy(f->emem, r, sizeof r), f->mhead = 0, f->mtail = 16;
    f->qhead = f->qtail;
    if (r[4]) return;
    f->locked = 2, f->looks = f->slow ? 3 : 0, f->hold = f->slow ? 6 : 0;
    if (!f->hold && f->fault != FAKE_LOCKED) start(f);
}

/* ---- registers ---- */
static int soon(struct fake *f) { return f->looks > 0 ? f->looks-- : 0; }
u32 fake_rd(struct fake *f, u32 r)
{
    u32 v;
    f->us++;
    if (f->fault == FAKE_DEAD) return ~0u;
    switch (r) {
    case 0x0: return 0x1b6000a1;
    case 0xa00: return f->fault == FAKE_OTHER_CHIP ? 0x196a1000 : 0x1b6a1000;
    case 0x1fa828: return f->wpr2 ? 0x3ff00000 : 0;
    case 0x1183a4: return f->mb;
    case 0xad00bc: return f->fault == FAKE_NO_BOOT || soon(f) ? 0x11 : 0xff;
    case 0x110040: return f->box[0];
    case 0x110044: return f->box[1];
    case 0x1100f4:
        if (f->locked == 2 && f->hold > 3) return f->hold--, 0xbadf4124;
        if (f->locked && f->fault == FAKE_LOCKED) return 0x2400;
        if (f->locked && f->box[0] == 0x2c) return 0x2400;
        if (f->locked && f->hold) return f->hold--, 0x2400;
        if (f->locked) start(f);
        return f->locked ? 0x2400 : 0x400;
    case 0x111388: return f->halted ? 0x10 : 0x80;
    case 0x8f2ac0: return f->ememc;
    case 0x8f2ac4:
        if (!(f->ememc >> 25 & 1)) complain(f, "the FSP's window does not move on with reads");
        v = f->ememc >> 2 & 0x3fff, f->ememc += 4;
        return f->emem[v & 255];
    case 0x8f2c00: return f->qhead;
    case 0x8f2c04: return f->fault == FAKE_FSP_BUSY ? f->qhead + 4 : f->qtail;
    case 0x8f2c80: return f->mhead;
    case 0x8f2c84: return f->fault == FAKE_FSP_SILENT || soon(f) ? f->mhead : f->mtail;
    case GSP_MMU_INVALIDATE:
        if (f->busy && f->fault != FAKE_NO_FORGET && !--f->busy) forget(f);
        return f->busy ? 0x80000000 : 0;
    case 0x9000: return f->seqreg[0];
    case 0x9004: return f->seqreg[1]++ > 4 ? 0x21 : 0x20;
    case 0x8f0320: case 0x8f0324: case 0x8f0328: case 0x8f032c: return r & 15;
    }
    complain(f, "it reads register 0x%x", r);
    return 0xbadf1100;
}
void fake_wr(struct fake *f, u32 r, u32 v)
{
    f->us++;
    if (r != 0x8f2ac4 && !f->calls) note(f, "register 0x%x = 0x%x", r, v);
    switch (r) {
    case 0x110c00: if (!f->late) commands(f, SLOTS); if (!f->late) while (go(f)) {} return;
    case 0x8f2ac0: f->ememc = v; return;
    case 0x8f2ac4:
        if (!(f->ememc >> 24 & 1)) complain(f, "the FSP's window does not move on with writes");
        f->emem[f->ememc >> 2 & 255] = v, f->ememc += 4;
        return;
    case 0x8f2c04: f->qtail = v; return;
    case 0x8f2c00: f->qhead = v, packet(f); if (!f->late) while (go(f)) {} return;
    case 0x8f2c84: f->mtail = v; return;
    case GSP_DOORBELL: doorbell(f, v); if (!f->late) while (go(f)) {} return;
    case 0x1704: case 0xb80f60: if (v) complain(f, "BAR1 is not to be mapped"); return;
    case 0x9000: f->seqreg[0] = v; return;
    case GSP_MMU_INVALIDATE: /* all addresses, all address spaces, what was written before it has arrived; and go */
        if ((v & ~0x180u) != 0x80000043) complain(f, "it is to forget 0x%x", v);
        if (f->busy) complain(f, "it is told to forget while it does");
        f->busy = f->slow || f->fault == FAKE_NO_FORGET ? 3 : 0;
        if (!f->busy) forget(f);
        return;
    }
    complain(f, "it writes register 0x%x", r);
}
u32 fake_cfg(struct fake *f, unsigned off, unsigned n)
{
    u32 v = off == 0 ? 0x2d0410de : off == 0x2c ? 0x12345678 : off == 8 ? 0x030000a1 : 0;
    (void)f;
    return n == 4 ? v : v & ((1u << 8 * n) - 1);
}
int fake_master(struct fake *f, int on)
{
    if (f->master != on) note(f, "bus master %s", on ? "on" : "off");
    f->master = on;
    return 0;
}
int fake_reset(struct fake *f)
{
    if (f->master) complain(f, "a reset while it may use the memory");
    if (f->fault == FAKE_NO_RESET) return -1;
    note(f, "reset");
    f->resets++, f->wpr2 = f->fault == FAKE_STUCK, f->up = f->locked = f->halted = 0, f->looks = f->slow ? 5 : 0;
    f->qhead = f->qtail = f->mhead = f->mtail = 0, f->nobj = 0, f->rooted = 0, f->nspace = 0, f->golden = 0, memset(f->common, 0, sizeof f->common), memset(f->ch, 0, (size_t)f->nch * sizeof *f->ch), f->own_at = 1 /* none */, forget(f), f->forgot = 0;
    return 0;
}

/* ---- as a struct gsp_bus ---- */
static u32 bus_rd(void *at, u32 r) { return fake_rd(at, r); }
static void bus_wr(void *at, u32 r, u32 v) { fake_wr(at, r, v); }
static u32 bus_cfg(void *at, unsigned o, unsigned n) { return fake_cfg(at, o, n); }
static int bus_master(void *at, int on) { return fake_master(at, on); }
static int bus_reset(void *at) { return fake_reset(at); }
static void *bus_dma(void *at, size_t n, int together, u64 *page, char *why) { snprintf(why, 256, "none"); return fake_dma(at, n, together, page); }
static void bus_wait(void *at, unsigned us)
{
    struct fake *f = at;
    f->us += us;
    if (f->master) work(f), commands(f, 1), go(f);
}
static u64 bus_now(void *at) { return ((struct fake *)at)->us; }
static void bus_say(void *at, const char *t) { snprintf(((struct fake *)at)->said, sizeof ((struct fake *)at)->said, "%s", t); }
void fake_bus(struct fake *f, struct gsp_bus *b)
{
    memset(b, 0, sizeof *b);
    b->at = f, b->rd = bus_rd, b->wr = bus_wr, b->cfg = bus_cfg, b->master = bus_master, b->reset = bus_reset;
    b->dma = bus_dma, b->dma_free = dma_free, b->lend = lend, b->take_back = take_back, b->look = look, b->wait = bus_wait, b->now = bus_now, b->say = bus_say;
    b->bar[0] = 0xf4000000, b->bar[1] = 0x6000000000ull, b->bar[3] = 0x6400000000ull, b->bus = 1, b->dev = f->dev;
    b->vram = fake_window(f), b->vram_size = (u64)f->window << 20;
}
const char *fake_said(struct fake *f) { return f->said; }
void fake_log(struct fake *f, const char *path)
{
    if (f->log) fclose(f->log);
    f->log = path ? fopen(path, "w") : 0;
}
void fake_set(struct fake *f, const char *name, unsigned v)
{
    if (!strcmp(name, "vram")) f->mb = v;
    else if (!strcmp(name, "fault")) f->fault = v;
    else if (!strcmp(name, "running")) f->wpr2 = f->master = (int)v;
    else if (!strcmp(name, "slow")) f->slow = v, f->looks = 3;
    else if (!strcmp(name, "late")) f->late = v;
    else if (!strcmp(name, "scatter")) f->scatter = v;
    else if (!strcmp(name, "dev")) f->dev = v;
    else if (!strcmp(name, "window")) f->window = v;
    else if (!strcmp(name, "regions")) f->regions = v;
    else if (!strcmp(name, "full")) f->full = v ? f->npages + (int)v - 1 : 0;
    else if (!strcmp(name, "forgetting")) f->busy = v ? 3 : 0;
    else if (!strcmp(name, "dry")) f->dry = (int)v;
    else if (!strcmp(name, "many")) f->many = (int)v;
    else if (!strcmp(name, "strange")) f->nprog = 0;
    else if (!strcmp(name, "channels")) free(f->ch), f->ch = calloc((size_t)(f->nch = (int)v), sizeof *f->ch), f->most = 4096;
    else if (!strcmp(name, "calls")) f->calls = (int)v, f->strict = 0;
    else complain(f, "no setting %s", name);
}
int fake_get(struct fake *f, const char *name)
{
    return !strcmp(name, "bad") ? f->bad : !strcmp(name, "pages") ? f->npages : !strcmp(name, "resets") ? f->resets : !strcmp(name, "master") ? f->master : !strcmp(name, "up") ? f->up && !f->halted : !strcmp(name, "objects") ? f->nobj : !strcmp(name, "forgot") ? f->forgot : !strcmp(name, "root") ? f->rooted : !strcmp(name, "system") ? (int)f->system : !strcmp(name, "small_heap") ? (int)f->small_heap
         : !strcmp(name, "stops") ? f->stops : !strcmp(name, "launches") ? f->launches : !strcmp(name, "copies") ? f->copies : !strcmp(name, "waits") ? f->waits : !strcmp(name, "dry_mb") ? f->dry_mb : !strcmp(name, "bells") ? f->bells : !strcmp(name, "golden") ? f->golden : -1;
}
void fake_code(struct fake *f, const void *code, size_t size, int kind) { f->prog[f->nprog].code = code, f->prog[f->nprog].size = size, f->prog[f->nprog++].kind = kind; }
struct fake *fake_new(void)
{
    struct fake *f = calloc(1, sizeof *f);
    if (f) f->mb = 32768, f->window = 256, f->own_at = 1, f->strict = 1, f->most = 256, f->ch = calloc((size_t)(f->nch = 40), sizeof *f->ch);
    return f;
}
void fake_del(struct fake *f)
{
    for (; f->oh != f->ot; f->oh++) free(f->out[f->oh % OUT].p);
    unmirror(f), free(f->here), free(f->next);
    if (f->vram) munmap(f->vram, f->mapped), close(f->fd);
    fake_log(f, 0), free(f->ch), free(f);
}

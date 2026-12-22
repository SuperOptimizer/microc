/* tests/t_gsp_mem.c: gsp_mem.c on the card of fakecard.c, which walks the page tables as a real one would, and remembers
   what it saw until it is told to forget (part of t_gsp). Every address is looked at before something is there, while it
   is, and afterwards. */
#include "fakecard.h"
#include "../ranges.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

typedef gsp_u8 u8;
typedef gsp_u32 u32;
typedef gsp_u64 u64;
static int bad;
#define CHECK(c, ...) ((c) ? (void)0 : (void)(printf("FAIL %s:%d: ", __FILE__, __LINE__), printf(__VA_ARGS__), printf("\n"), bad++)) /* (an expression) */
enum { ROOT = 0xc1e00004, DEV = 0xcf000001, SPACE = 0xcf000003, OURS = 0xcf000004, PG = 4096 };
#define MB (1ull << 20)
#define GB (1ull << 30)

static u32 seed;
static u32 rnd(u32 n) { return seed = seed * 1664525 + 1013904223, (seed >> 8) % n; }

struct card { struct fake *f; struct gsp_bus b; struct gsp *g; struct gsp_mem *m; u64 left; int tables; };
/* the firmware started, page tables, and an address space for them: the firmware knows where they are */
static int begin(struct card *c, const char *dir, u32 vram, u32 window, u32 slow, u32 regions)
{
    char why[256] = "";
    u32 dev[14] = {0, ROOT}, space[12] = {0, 1 << 3 | 1 << 6}, root[30] = {0};
    u64 all;
    memset(c, 0, sizeof *c), c->f = fake_new();
    fake_set(c->f, "vram", vram), fake_set(c->f, "window", window), fake_set(c->f, "slow", slow), fake_set(c->f, "scatter", slow), fake_set(c->f, "regions", regions), fake_bus(c->f, &c->b);
    if (!(c->g = gsp_start(&c->b, dir, why))) return CHECK(0, "start: %s", why), -1;
    if (slow) fake_set(c->f, "forgetting", 1);
    if (!(c->m = gsp_mem_open(c->g))) return CHECK(0, "open: %s", gsp_why(c->g)), -1;
    long e = gsp_rm_alloc(c->g, ROOT, 0, ROOT, 0, root, sizeof root);
    if (!e) e = gsp_rm_alloc(c->g, ROOT, ROOT, DEV, 0x80, dev, sizeof dev);
    if (!e) e = gsp_rm_alloc(c->g, ROOT, DEV, OURS, 0x90f1, space, sizeof space);
    if (!e) e = gsp_mem_attach(c->m, ROOT, DEV, OURS);
    CHECK(!e && fake_get(c->f, "root"), "attach: 0x%lx, %s", e, gsp_why(c->g));
    gsp_mem_left(c->m, &c->left, &all), c->tables = fake_tables(c->f);
    CHECK(c->left == all - 2 * MB && c->tables == 1, "at first %llu of %llu are free, %d tables", c->left, all, c->tables);
    return 0;
}
static void end(struct card *c, int fine)
{
    char why[256] = "";
    if (c->m) {
        u64 left, all;
        gsp_mem_left(c->m, &left, &all);
        if (fine) CHECK(left == c->left, "%llu bytes are gone", c->left - left), CHECK(fake_tables(c->f) == c->tables, "%d tables, not %d", fake_tables(c->f), c->tables);
    }
    if (c->g) CHECK((gsp_stop(c->g, why) == 0) == fine, "stop: %s", why);
    if (c->m) gsp_mem_close(c->m);
    bad += fake_get(c->f, "bad"), fake_del(c->f);
}
static void nothing(struct card *c, u64 va, u64 size) /* the card sees nothing there: first, last, some between */
{
    u64 page;
    int host;
    for (int i = 0; i < 6; i++) {
        u64 a = va + (i == 0 ? 0 : i == 1 ? size - 1 : (u64)rnd(1 << 24) * 257 % size), at = fake_look(c->f, a, &host, &page);
        CHECK(at == ~0ull, "0x%llx is still at 0x%llx", a, at);
    }
}
static void there(struct card *c, const struct gsp_buf *b, u64 step) /* the card sees each piece where it is, in large pages if it can */
{
    u64 at = b->va, page, sum = 0;
    int host;
    for (int i = 0; i < b->nseg; i++) {
        for (u64 k = 0; k < b->seg[i].size; k += step ? step : b->seg[i].size - k > PG ? b->seg[i].size - PG : PG) {
            u64 o = k + rnd(PG), p = fake_look(c->f, at + o, &host, &page), most = PG;
            CHECK(p == b->seg[i].at + o && host == (b->kind == GSP_HOST), "0x%llx is at 0x%llx (%d), not 0x%llx", at + o, p, host, b->seg[i].at + o);
            if (host) CHECK(fake_at(c->f, p) == (char *)b->cpu + sum + o, "0x%llx is another page of the computer's", at + o);
            else if (b->cpu) CHECK((char *)b->cpu + sum + o == (char *)fake_window(c->f) + p, "the CPU has it somewhere else");
            for (u64 s = 512 * MB; s > PG; s = s == 512 * MB ? 2 * MB : s == 2 * MB ? 64 << 10 : PG) { /* the largest page around it that is whole */
                u64 d = (at + o) & (s - 1);
                if (d <= o && s - d <= b->seg[i].size - o && !((p - d) & (s - 1))) { most = s; break; }
            }
            CHECK(page == most, "0x%llx is in a page of 0x%llx, not 0x%llx", at + o, page, most);
            if (bad) return;
        }
        at += b->seg[i].size, sum += b->seg[i].size;
    }
    CHECK(sum == b->size && at == b->va + b->size, "%llu bytes of %llu", sum, b->size);
}
static int meet(const struct gsp_buf *a, const struct gsp_buf *b)
{
    if (a->va < b->va + b->size && b->va < a->va + a->size) return 1;
    for (int i = 0; i < a->nseg; i++)
        for (int k = 0; k < b->nseg && (a->kind == GSP_HOST) == (b->kind == GSP_HOST); k++)
            if (a->seg[i].at < b->seg[k].at + b->seg[k].size && b->seg[k].at < a->seg[i].at + a->seg[i].size) return 1;
    return 0;
}

/* ---- which parts are free: against a list of all of them ---- */
static void ranges(void)
{
    static u8 is[500];
    struct ranges f = {0};
    for (int i = 0; i < 60000 && !bad; i++) {
        u32 few = rnd(4) ? 6 : 90;
        u64 n = 1 + rnd(few), al = 1ull << rnd(6), lo = rnd(3) ? 0 : rnd(500), hi = rnd(3) ? 500 : rnd(501), at = rnd(500), want = RANGES_NONE, left = 0, big = 0, where = 0;
        int high = rnd(2), all = at + n <= 500, none = all, pieces = 0;
        for (u64 k = at; k < at + n && k < 500; k++) all &= is[k], none &= !is[k];
        if (rnd(2)) {
            int e = ranges_give(&f, at, n);
            if (at + n <= 500) CHECK((e == 0) == none, "give %llu + %llu: %d", at, n, e);
            else if (!e) ranges_take(&f, at, n);
            if (none) memset(is + at, 1, n);
        } else {
            int e = ranges_take(&f, at, n);
            CHECK((e == 0) == all, "take %llu + %llu: %d", at, n, e);
            if (all) memset(is + at, 0, n);
        }
        for (u64 a = 0; a + n <= 500; a += al) {
            int k = 0;
            while (a >= lo && a + n <= hi && k < (int)n && is[a + (u64)k]) k++;
            if (k == (int)n && (want == RANGES_NONE || high)) want = a;
        }
        CHECK(ranges_find(&f, n, al, lo, hi, high) == want, "%llu at a multiple of %llu in %llu-%llu: %llu, not %llu", n, al, lo, hi, ranges_find(&f, n, al, lo, hi, high), want);
        for (u64 a = 0; a < 500; a += al) { /* whole pieces of al from a on, in one range */
            u64 k = a >= lo ? 0 : 500;
            while (k < 500 && a + k < hi && a + k < 500 && is[a + k]) k++;
            if (k < 500 && k / al * al > big) big = k / al * al;
        }
        u64 got = ranges_largest(&f, al, lo, hi, &where);
        CHECK(got == big, "the largest is %llu, not %llu", got, big);
        for (u64 k = 0; k < got; k++) CHECK(!(where % al) && is[where + k], "that is not free");
        for (int k = 0; k < 500; k++) left += is[k], pieces += is[k] && (!k || !is[k - 1]);
        CHECK(left == f.left && pieces == f.n, "%llu in %d pieces, not %llu in %d", f.left, f.n, left, pieces);
    }
    free(f.r);
}

/* ---- buffers of all kinds and sizes, for a while ---- */
static void many(const char *dir, u32 vram, u32 window, u32 slow, u32 regions)
{
    enum { N = 60 };
    static struct gsp_buf b[N];
    struct card c;
    u64 used = 0, all, left;
    int tables = 0, pieces = 0, seen = 0;
    memset(b, 0, sizeof b);
    if (begin(&c, dir, vram, window, slow, regions)) return end(&c, 0);
    for (int i = 0; i < (slow ? 1200 : 5000) && !bad; i++) {
        int k = (int)rnd(N);
        if (b[k].size) {
            u64 va = b[k].va, size = b[k].size;
            if (!rnd(3)) there(&c, &b[k], 0);
            if (b[k].kind != GSP_HOST) used -= size;
            CHECK(!gsp_mem_free(c.m, &b[k]) && !b[k].size && !b[k].seg, "free: %s", gsp_why(c.g));
            nothing(&c, va, size);
            continue;
        }
        u32 what = rnd(20);
        int kind = what < 4 ? GSP_HOST : what < 7 ? GSP_VRAM_SEEN : what < 9 ? GSP_VRAM | GSP_WHOLE : GSP_VRAM;
        u32 most = rnd(8) ? 40 : 1800, times = rnd(kind == GSP_HOST ? 2 : kind == GSP_VRAM_SEEN ? 12 : most); /* (one by one: each compiler has its own order) */
        u64 size = 1 + (u64)rnd(1 << 20) * times, va = 0;
        if (!rnd(5)) { /* where we say: is it free? */
            va = 0x7000000000ull + (u64)rnd(200) * 0x7ff3000;
            for (int j = 0; j < N; j++) if (b[j].size && b[j].va < va + size + size / 2 + 2 * MB && va < b[j].va + b[j].size) va = 0;
            if (va) nothing(&c, va, size);
        }
        int e = gsp_mem_alloc(c.m, size, kind, va, &b[k]);
        gsp_mem_left(c.m, &left, &all);
        if (e) {
            CHECK(!b[k].size && !b[k].seg, "something is left of what failed");
            CHECK(kind != GSP_HOST && (left < size + size / 4 + 65536 || kind != GSP_VRAM), "%llu bytes, kind %d, at 0x%llx, %llu are free: %s", size, kind, va, left, gsp_why(c.g));
            continue;
        }
        u64 round = kind == GSP_HOST || size < 65536 ? PG : size >= 2 * MB && (-size & (2 * MB - 1)) * 4 <= size ? 2 * MB : 65536;
        CHECK(b[k].size == ((size + round - 1) & ~(round - 1)) && (!va || b[k].va == va) && (slow || kind != GSP_HOST || b[k].nseg == 1), "%llu bytes for %llu at 0x%llx", b[k].size, size, b[k].va);
        CHECK(!!b[k].cpu == (kind == GSP_HOST || kind == GSP_VRAM_SEEN) && (kind == GSP_VRAM || kind == GSP_HOST || b[k].nseg == 1), "kind %d: %p, %d pieces", kind, b[k].cpu, b[k].nseg);
        for (int j = 0; j < N; j++) if (j != k && b[j].size) CHECK(!meet(&b[j], &b[k]), "two buffers meet");
        if (b[k].kind != GSP_HOST) used += b[k].size, pieces += b[k].nseg > 1;
        seen += b[k].kind == GSP_VRAM_SEEN;
        there(&c, &b[k], b[k].size < 4 * MB ? PG : 0);
        u64 behind = b[k].va + b[k].size;
        for (int j = 0; j < N; j++) if (b[j].size && b[j].va == behind) behind = 0;
        nothing(&c, behind, 1);
        int t = i % 50 ? 0 : fake_tables(c.f);
        if (t > tables) tables = t;
        CHECK(!((c.left - left - used) % (2 * MB)), "%llu bytes are used, %llu gone", used, c.left - left);
    }
    CHECK(tables > 20 && pieces > 3 && seen > 20, "that was no test: %d tables, %d in pieces, %d seen", tables, pieces, seen);
    for (int k = 0; k < N; k++) {
        if (b[k].size && !bad) there(&c, &b[k], 0);
        CHECK(!gsp_mem_free(c.m, &b[k]), "free: %s", gsp_why(c.g));
    }
    end(&c, 1);
}

/* ---- pages by hand: what is refused, and that nothing changes then ---- */
static void refuse(struct card *c, u64 va, const struct gsp_seg *s, int n, int host, const char *why)
{
    int t = fake_tables(c->f);
    CHECK(gsp_map(c->m, va, s, n, host) == -1 && !strncmp(gsp_why(c->g), why, strlen(why)), "0x%llx: \"%s\", not \"%s\"", va, gsp_why(c->g), why);
    CHECK(fake_tables(c->f) == t, "%d tables, not %d", fake_tables(c->f), t);
}
static void keep(struct card *c, u64 va, u64 size, const char *why)
{
    CHECK(gsp_unmap(c->m, va, size) == -1 && !strncmp(gsp_why(c->g), why, strlen(why)), "0x%llx + 0x%llx: \"%s\", not \"%s\"", va, size, gsp_why(c->g), why);
}
static void by_hand(const char *dir)
{
    struct card c;
    const u64 V = 1ull << 46, top = (1ull << 57) - 8 * MB;
    struct gsp_seg a = {4 * GB, GB}, two[2] = {{6 * GB, 3 * PG}, {6 * GB + 64 * MB + 3 * PG, 4 * MB}}, one = {8 * GB, PG}, x, last[2] = {{7 * GB, 2 * MB}, {7 * GB + 8 * MB, 2 * MB}};
    u64 page;
    int host;
    if (begin(&c, dir, 16384, 256, 0, 0)) return end(&c, 0);
#define AT(va) fake_look(c.f, va, &host, &page)
    CHECK(!gsp_map(c.m, V, &a, 1, 0) && AT(V + GB - 1) == 5 * GB - 1 && page == 512 * MB, "a large one");
    CHECK(!gsp_map(c.m, V + GB, two, 2, 0) && AT(V + GB + 3 * PG) == two[1].at && page == PG && AT(V + GB + 64 * 1024) == 6 * GB + 64 * MB + 65536 && page == 65536, "two pieces: 0x%llx", page);
    CHECK(AT(V + GB + 2 * MB) == 6 * GB + 66 * MB && page == 2 * MB && AT(V + GB + 4 * MB) == 6 * GB + 68 * MB && page == PG && AT(V + GB + 4 * MB + 3 * PG) == ~0ull, "the pages change");
    int t = fake_tables(c.f), n = fake_get(c.f, "forgot");
    refuse(&c, V + 512 * MB, &one, 1, 0, "something is mapped at 0x400020000000 already");
    refuse(&c, V + GB + 3 * MB, &one, 1, 0, "something is mapped");
    refuse(&c, V + GB + 65536 * 3, &one, 1, 0, "something is mapped");                         /* 4 KB in one of 64 KB */
    x.at = 8 * GB, x.size = 65536, refuse(&c, V + GB, &x, 1, 0, "something is mapped");        /* 64 KB on some of 4 KB */
    x.size = 2 * MB, refuse(&c, V + GB, &x, 1, 0, "something is mapped");                      /* 2 MB on tables of both kinds */
    refuse(&c, V + GB + 4 * MB, &x, 1, 0, "something is mapped");
    x.size = GB, refuse(&c, V + GB, &x, 1, 0, "something is mapped");
    x.size = 2 * GB, refuse(&c, V - GB, &x, 1, 0, "something is mapped at 0x400000000000 already"); /* the first half was there for a moment */
    nothing(&c, V - GB, GB);
    x.at = 8 * GB + PG, x.size = 512 * MB, refuse(&c, V - 256 * MB, &x, 1, 0, "something is mapped at 0x400000000000 already"); /* of 4 KB, many tables */
    nothing(&c, V - 256 * MB, 256 * MB);
    x.at = 8 * GB, x.size = 2 * MB, refuse(&c, V + GB + 2 * MB, &x, 1, 0, "something is mapped");      /* 2 MB on the same */
    x.size = 65536, refuse(&c, V + GB + 4 * MB, &x, 1, 0, "something is mapped");              /* 64 KB on 4 KB, and there is no table for that yet */
    x.size = 65536, CHECK(!gsp_map(c.m, V + 3 * GB, &x, 1, 0) && !gsp_map(c.m, V + 3 * GB + 6 * MB - PG, &one, 1, 0), "%s", gsp_why(c.g));
    x.size = 2 * MB, refuse(&c, V + 3 * GB, &x, 1, 0, "something is mapped");                  /* 2 MB on a table of 64 KB */
    x.size = 65536, refuse(&c, V + 3 * GB + 6 * MB - 65536, &x, 1, 0, "something is mapped");  /* 64 KB on its last 4 KB */
    CHECK(!gsp_unmap(c.m, V + 3 * GB, 65536) && !gsp_unmap(c.m, V + 3 * GB + 6 * MB - PG, PG), "%s", gsp_why(c.g));
    CHECK(fake_tables(c.f) == t && fake_get(c.f, "forgot") > n && AT(V) == 4 * GB && AT(V + GB) == 6 * GB, "what was there is not any more");
    refuse(&c, V + 1, &one, 1, 0, "not an address"), refuse(&c, 0, &one, 1, 0, "not an address"), refuse(&c, 1ull << 57, &one, 1, 0, "not an address"), refuse(&c, V, 0, 0, 0, "not an address");
    x.size = 16 * MB, refuse(&c, top, &x, 1, 1, "not an address");
    refuse(&c, GSP_VA_ITS, &one, 1, 0, "0x100000000 is in the firmware's"), refuse(&c, GSP_VA_ITS + GSP_VA_ITS_SIZE - PG, &one, 1, 0, "0x11ffff000 is in"), refuse(&c, GSP_VA_ITS - 8 * MB, &x, 1, 0, "0xff800000 is in");
    x.at = 16 * GB, refuse(&c, V + 8 * GB, &x, 1, 0, "a piece of memory"), x.at -= 8 * MB, refuse(&c, V + 8 * GB, &x, 1, 0, "a piece of memory"), x.at++, x.size = PG, refuse(&c, V + 8 * GB, &x, 1, 0, "a piece of memory");
    x.at = 8 * GB, x.size = PG + 8, refuse(&c, V + 8 * GB, &x, 1, 0, "a piece of memory"), x.size = 0, refuse(&c, V + 8 * GB, &x, 1, 0, "a piece of memory");
    x.at = 1ull << 52, x.size = PG, refuse(&c, V + 8 * GB, &x, 1, 1, "a piece of memory");
    /* the last addresses, and those around the firmware's */
    CHECK(!gsp_map(c.m, top, last, 2, 0) && AT(top + 4 * MB - 1) == last[1].at + 2 * MB - 1 && !gsp_map(c.m, GSP_VA_ITS - PG, &one, 1, 0) && !gsp_map(c.m, GSP_VA_ITS + GSP_VA_ITS_SIZE, &one, 1, 0) && AT(GSP_VA_ITS - 1) == 8 * GB + PG - 1, "%s", gsp_why(c.g));
    CHECK(!gsp_unmap(c.m, top, 4 * MB) && !gsp_unmap(c.m, GSP_VA_ITS - PG, PG) && !gsp_unmap(c.m, GSP_VA_ITS + GSP_VA_ITS_SIZE, PG), "%s", gsp_why(c.g));
    keep(&c, V, 2 * MB, "0x400000200000 is in the middle of a page"), keep(&c, V + 2 * MB, 510 * MB, "0x400000200000 is in the middle of a page"), keep(&c, V + 2 * MB, 600 * MB, "0x400000200000 is in the middle of a page"), keep(&c, V + GB + 2 * MB, 2 * MB + 4 * PG, "nothing is mapped at 0x400040403000");
    keep(&c, V + GB + 65536, PG, "0x400040011000 is in the middle"), keep(&c, V - PG, 2 * PG, "nothing is mapped at 0x3ffffffff000"), keep(&c, V, 0, "not a range"), keep(&c, V + 5, PG, "not a range"), keep(&c, (1ull << 57) - PG, 2 * PG, "not a range");
    keep(&c, GSP_VA_ITS, PG, "nothing is mapped"), keep(&c, ~0ull - PG + 1, PG, "not a range");
    CHECK(fake_tables(c.f) == t, "%d tables, not %d", fake_tables(c.f), t);
    /* some of what was mapped together, and what was not together */
    CHECK(!gsp_unmap(c.m, V + 512 * MB, 512 * MB + 2 * PG) && AT(V + 512 * MB - 1) == 4 * GB + 512 * MB - 1 && AT(V + GB + 2 * PG) == 6 * GB + 2 * PG, "%s", gsp_why(c.g));
    nothing(&c, V + 512 * MB, 512 * MB + 2 * PG);
    CHECK(!gsp_map(c.m, V + GB, &one, 1, 1) && AT(V + GB + 5) == 8 * GB + 5 && host, "the computer's");
    CHECK(!gsp_unmap(c.m, V + GB, PG) && !gsp_unmap(c.m, V + GB + 2 * PG, 4 * MB + PG) && !gsp_unmap(c.m, V, 512 * MB), "%s", gsp_why(c.g));
    /* addresses alone */
    u64 v = gsp_va_take(c.m, 64 * MB, 2 * MB), w = gsp_va_take(c.m, PG, 512 * MB);
    struct gsp_buf b, small;
    CHECK(v && w && !(v % (2 * MB)) && !(w % (512 * MB)) && gsp_mem_alloc(c.m, PG, GSP_VRAM, v + MB, &b) == -1 && !strncmp(gsp_why(c.g), "the addresses from 0x", 21), "%s", gsp_why(c.g));
    CHECK(gsp_mem_alloc(c.m, PG, GSP_VRAM, GSP_VA_ITS + MB, &b) == -1 && gsp_mem_alloc(c.m, PG, GSP_VRAM, 77, &b) == -1 && gsp_mem_alloc(c.m, 0, GSP_VRAM, 0, &b) == -1 && gsp_mem_alloc(c.m, PG, 3, 0, &b) == -1, "that should not go");
    CHECK(!gsp_va_give(c.m, v, 64 * MB) && !gsp_va_give(c.m, w, PG) && gsp_va_give(c.m, w, PG) == -1 && !gsp_va_take(c.m, PG, 3 * PG) && !gsp_va_take(c.m, 5, PG) && !gsp_va_take(c.m, 1ull << 47, PG), "addresses");
    CHECK(!gsp_mem_alloc(c.m, 5, GSP_VRAM_SEEN, 0, &small) && small.size == PG && small.seg[0].at < 16 * MB, "%s", gsp_why(c.g));
    CHECK(!gsp_mem_alloc(c.m, 8 * GB, GSP_VRAM | GSP_WHOLE, 0, &b) && b.nseg == 1 && AT(b.va + 5 * GB) == b.seg[0].at + 5 * GB && page == 512 * MB, "8 GB: %s", gsp_why(c.g));
    CHECK(!gsp_mem_free(c.m, &b) && !gsp_mem_free(c.m, &b) && !gsp_mem_free(c.m, &small), "free");
    end(&c, 1);
}

/* ---- the address space that the firmware manages; the one that it does not ---- */
/* memory of the caller's, at the address it has for the CPU; and the card's at another place, too */
static void lent(const char *dir)
{
    static const u64 at[][2] = {{0, PG}, {PG, 7 * PG}, {3 * PG, 2 * MB}, {0, 2 * MB}, {2 * MB, 6 * MB}, {2 * MB - PG, 4 * MB + 5 * PG}, {0, 16 * MB}, {64 << 10, 64 << 10}};
    struct card c;
    if (begin(&c, dir, 4096, 256, 0, 0)) return;
    char *room = mmap(0, 20 * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), *p = room + (-(size_t)room & (2 * MB - 1)), *q = p + 16 * MB;
    struct gsp_buf b, d;
    CHECK(room != MAP_FAILED, "memory for the test");
    for (size_t i = 0; i < 2 * sizeof at / sizeof *at; i++) {
        const u64 *a = at[i % 8], va = (size_t)p + a[0] + (i < 8 ? 0 : 0x100000000ull + PG); /* (the second time at another address) */
        nothing(&c, va, a[1]);
        CHECK(!gsp_mem_lend(c.m, p + a[0], a[1], va, &b), "lend %zu: %s", i, gsp_why(c.g));
        CHECK(b.va == va && b.size == a[1] && b.cpu == p + a[0] && b.kind == GSP_LENT, "lent %zu", i);
        for (u64 o = 0; o < a[1]; o += PG) {
            int host = 0;
            u64 page, x = fake_look(c.f, va + o, &host, &page);
            if (x == ~0ull || !host || fake_at(c.f, x) != p + a[0] + o) { CHECK(0, "lent %zu: +0x%llx is elsewhere", i, o); break; }
            if (i == 6) CHECK(page == 2 * MB, "a page of %llu", page);
        }
        if (i % 3) CHECK(gsp_mem_lend(c.m, p + a[0], PG, va, &d) == -1 && strstr(gsp_why(c.g), "are not free"), "twice: %s", gsp_why(c.g));
        CHECK(!gsp_mem_free(c.m, &b), "free: %s", gsp_why(c.g)), nothing(&c, va, a[1]);
    }
    CHECK(gsp_mem_lend(c.m, p + 1, PG, 0x3000000000, &b) == -1 && gsp_mem_lend(c.m, p, PG + 8, 0x3000000000, &b) == -1 && gsp_mem_lend(c.m, p, 0, 0x3000000000, &b) == -1 && gsp_mem_lend(c.m, p, PG, 0x3000000010, &b) == -1, "parts of pages");
    CHECK(gsp_mem_lend(c.m, p, PG, GSP_VA_ITS + 5 * PG, &b) == -1 && strstr(gsp_why(c.g), "are not free"), "the firmware's addresses: %s", gsp_why(c.g));
    fake_set(c.f, "full", 4);
    CHECK(gsp_mem_lend(c.m, p, 4 * PG, (size_t)p, &b) == -1 && strstr(gsp_why(c.g), "of the computer's memory: none"), "no more: %s", gsp_why(c.g));
    fake_set(c.f, "full", 0);
    int pages = fake_get(c.f, "pages"), n = 0;
    CHECK(!gsp_mem_lend(c.m, p, 4 * PG, (size_t)p, &b) && fake_get(c.f, "pages") == pages + 4 && !gsp_mem_free(c.m, &b) && fake_get(c.f, "pages") == pages, "then: %s", gsp_why(c.g));
    static struct gsp_buf all[600]; /* no room for page tables: it is not lent, then */
    for (u64 k = 4096 * MB; k >= PG; k /= 2) while (n < 600 && !gsp_mem_alloc(c.m, k, GSP_VRAM, 0x5000000000 + ((u64)n << 33), &all[n])) n++;
    while (n > 0 && n < 600 && !gsp_mem_alloc(c.m, PG, GSP_VRAM, all[0].va + all[0].size + (u64)n * PG, &all[n])) n++; /* (what the last tries had for tables) */
    int k = 0; /* (there are some tables in reserve) */
    while (n < 600 && !gsp_mem_lend(c.m, p + k * 4 * PG, 4 * PG, 0x700000000000 + ((u64)k << 30), &all[n])) n++, k++;
    CHECK(n < 600 && k > 0 && strstr(gsp_why(c.g), "memory") && fake_get(c.f, "pages") == pages + 4 * k, "without room for tables: %d, %d, %s", n, k, gsp_why(c.g));
    CHECK(gsp_mem_lend(c.m, p + k * 4 * PG, 4 * PG, 0x700000000000 + ((u64)k << 30), &b) == -1 && fake_get(c.f, "pages") == pages + 4 * k, "and again: %s", gsp_why(c.g));
    while (n) CHECK(!gsp_mem_free(c.m, &all[--n]), "free: %s", gsp_why(c.g));
    CHECK(!gsp_mem_lend(c.m, p, 4 * PG, 0x700000000000 + ((u64)k << 30), &b) && !gsp_mem_free(c.m, &b), "with it: %s", gsp_why(c.g));
    /* the card's: what is written at one place is there at the other, and nothing beside it */
    CHECK(!gsp_mem_alloc(c.m, 3 * PG, GSP_VRAM_SEEN, 0, &d) && !gsp_mem_alloc(c.m, 100 << 10, GSP_VRAM_SEEN, 0x2000000000, &b), "seen: %s", gsp_why(c.g));
    munmap(q, b.size);
    CHECK(b.size == gsp_mem_size(100 << 10) && b.size == 128 << 10 && gsp_mem_size(1) == PG && gsp_mem_size(9 * MB) == 10 * MB, "sizes");
    CHECK(!gsp_mem_look(c.m, &b, q), "look: %s", gsp_why(c.g));
    memset(b.cpu, 1, b.size), memset(d.cpu, 2, d.size), memset(q, 3, b.size);
    for (u64 i = 0; i < b.size; i += 511) if (((char *)b.cpu)[i] != 3) { CHECK(0, "it is somewhere else at +0x%llx", i); break; }
    CHECK(((char *)d.cpu)[0] == 2 && ((char *)d.cpu)[d.size - 1] == 2, "it is where something else is");
    CHECK(gsp_mem_look(c.m, &b, q + PG) == -1 && strstr(gsp_why(c.g), "not to be had"), "where something is: %s", gsp_why(c.g));
    munmap(q, b.size);
    CHECK(!gsp_mem_free(c.m, &b) && !gsp_mem_free(c.m, &d) && !gsp_mem_alloc(c.m, PG, GSP_VRAM, 0, &b), "free");
    CHECK(gsp_mem_look(c.m, &b, q) == -1 && strstr(gsp_why(c.g), "does not see it"), "what the CPU does not see: %s", gsp_why(c.g));
    CHECK(!gsp_mem_free(c.m, &b), "free");
    munmap(room, 20 * MB), end(&c, 1);
}
static void spaces(const char *dir)
{
    struct card c;
    u32 p[12] = {0};
    struct gsp_seg one = {8 * GB, PG};
    u64 page;
    int host;
    if (begin(&c, dir, 16384, 256, 1, 0)) return end(&c, 0);
    CHECK(gsp_mem_attach(c.m, ROOT, DEV, OURS) == 0x40 && gsp_mem_attach(c.m, ROOT, DEV, 77) == 0x57 && gsp_mem_share(c.m, ROOT, OURS + 5) == 0x57, "what the firmware refuses");
    c.tables = fake_tables(c.f) + 0;
    CHECK(!gsp_rm_alloc(c.g, ROOT, DEV, SPACE, 0x90f1, p, sizeof p), "%s", gsp_why(c.g));
    CHECK(!gsp_map(c.m, GSP_VA_ITS - PG, &one, 1, 0) && !gsp_mem_share(c.m, ROOT, SPACE), "share: %s", gsp_why(c.g)); /* (what is next to it stays; and that goes without its tables) */
    CHECK(AT(GSP_VA_ITS - PG) == 8 * GB && !gsp_unmap(c.m, GSP_VA_ITS - PG, PG), "%s", gsp_why(c.g));
    c.tables = fake_tables(c.f);
    CHECK(c.tables == 4, "%d tables above the firmware's part", c.tables);
    CHECK(!gsp_map(c.m, GSP_VA_ITS + GSP_VA_ITS_SIZE, &one, 1, 0) && AT(GSP_VA_ITS + GSP_VA_ITS_SIZE) == 8 * GB && !gsp_unmap(c.m, GSP_VA_ITS + GSP_VA_ITS_SIZE, PG) && fake_tables(c.f) == 4, "%s", gsp_why(c.g));
    CHECK(!gsp_mem_detach(c.m, ROOT, DEV, OURS) && !fake_get(c.f, "root") && gsp_mem_detach(c.m, ROOT, DEV, OURS) == 0x40 && !gsp_mem_attach(c.m, ROOT, DEV, OURS), "detach: %s", gsp_why(c.g));
    end(&c, 1);
}

/* ---- no memory of one kind or the other, and what else can be wrong ---- */
static void trouble(const char *dir)
{
    static struct gsp_buf b[400], x;
    struct card c;
    struct gsp_seg s = {4 * GB + PG, 2 * MB * 512};
    u64 left, all;
    int n = 0;
    if (begin(&c, dir, 16384, 256, 0, 1)) return end(&c, 0);
    /* the computer's: none; and none for more */
    fake_set(c.f, "full", 1);
    CHECK(gsp_mem_alloc(c.m, PG, GSP_HOST, 0, &x) == -1 && !strcmp(gsp_why(c.g), "4 KB of the computer's memory: none"), "%s", gsp_why(c.g));
    fake_set(c.f, "full", 5), CHECK(gsp_mem_alloc(c.m, 5 * PG, GSP_HOST, 0, &x) == -1 && !gsp_mem_alloc(c.m, 4 * PG, GSP_HOST, 0, &x) && !gsp_mem_free(c.m, &x), "%s", gsp_why(c.g));
    fake_set(c.f, "full", 0);
    /* the card's: all of it; with some pieces of it back, only in pieces */
    while (n < 400 && !gsp_mem_alloc(c.m, 60 * MB, GSP_VRAM, 0, &b[n])) n++;
    gsp_mem_left(c.m, &left, &all);
    CHECK(n > 240 && left < 62 * MB && !strncmp(gsp_why(c.g), "no 61440 KB of the card's memory: ", 34), "%d, %llu: %s", n, left, gsp_why(c.g));
    for (int i = 0; i < 40; i++) CHECK(!gsp_mem_free(c.m, &b[i * 3]), "%s", gsp_why(c.g));
    CHECK(gsp_mem_alloc(c.m, 600 * MB, GSP_VRAM | GSP_WHOLE, 0, &x) == -1 && strstr(gsp_why(c.g), "in one piece: "), "%s", gsp_why(c.g));
    CHECK(!gsp_mem_alloc(c.m, 1200 * MB, GSP_VRAM, 0, &x) && x.nseg >= 10, "%s", gsp_why(c.g)), there(&c, &x, MB);
    for (int i = 0; i < n; i++) CHECK(!gsp_mem_free(c.m, &b[i]), "%s", gsp_why(c.g));
    CHECK(!gsp_mem_free(c.m, &x), "%s", gsp_why(c.g));
    /* what the CPU sees: used up, so no tables either; and the half of them that there was room for is gone again */
    for (n = 0; n < 400 && !gsp_mem_alloc(c.m, 2 * MB, GSP_VRAM_SEEN, 0, &b[n]);) n++;
    CHECK(n > 100 && n < 128 && strstr(gsp_why(c.g), "where the CPU sees it: "), "%d: %s", n, gsp_why(c.g));
    int t = fake_tables(c.f);
    CHECK(gsp_map(c.m, 1ull << 45, &s, 1, 0) == -1 && !strcmp(gsp_why(c.g), "no memory for page tables that the CPU sees") && fake_tables(c.f) == t, "%s", gsp_why(c.g)), nothing(&c, 1ull << 45, s.size);
    /* the last ones, in every way: three tables are needed for a page that is far from others, and none is left without use */
    for (int r = 0; r < 3; r++) {
        struct gsp_seg one = {8 * GB, PG};
        int k = 0;
        for (int i = 0; i < r; i++) CHECK(!gsp_map(c.m, (1ull << 48) + i * 2 * MB, &one, 1, 0), "%s", gsp_why(c.g));
        while (k < 512 && !gsp_map(c.m, (1ull << 45) + ((u64)k << 38), &one, 1, 0)) k++;
        CHECK(k > 8 && k < 250, "%d pages", k), fake_tables(c.f), nothing(&c, (1ull << 45) + ((u64)k << 38), PG);
        while (k--) CHECK(!gsp_unmap(c.m, (1ull << 45) + ((u64)k << 38), PG), "%s", gsp_why(c.g));
        for (int i = 0; i < r; i++) CHECK(!gsp_unmap(c.m, (1ull << 48) + i * 2 * MB, PG), "%s", gsp_why(c.g));
        CHECK(fake_tables(c.f) == t, "%d tables, not %d", fake_tables(c.f), t);
    }
    CHECK(!gsp_mem_alloc(c.m, GB, GSP_VRAM, 1ull << 45, &x) && x.nseg == 1 && /* (that takes few tables) */
          !gsp_mem_free(c.m, &x), "%s", gsp_why(c.g));
    for (int i = 0; i < n; i++) CHECK(!gsp_mem_free(c.m, &b[i]), "%s", gsp_why(c.g));
    CHECK(!gsp_map(c.m, 1ull << 45, &s, 1, 0) && !gsp_unmap(c.m, 1ull << 45, s.size), "%s", gsp_why(c.g));
    /* the card does not forget: then what was given is not taken back, and there is no going on */
    CHECK(!gsp_mem_alloc(c.m, PG, GSP_HOST, 0, &x), "%s", gsp_why(c.g));
    fake_set(c.f, "fault", FAKE_NO_FORGET);
    CHECK(gsp_mem_free(c.m, &x) == -1 && x.size == PG && x.cpu && !strcmp(gsp_why(c.g), "the card does not forget its translations") && gsp_poll(c.g) == -1, "%s", gsp_why(c.g));
    end(&c, 0), free(x.seg), free(x.cpu); /* (now that the card is stopped) */
    /* only small gaps: then in small pages */
    if (begin(&c, dir, 1100, 256, 0, 0)) return end(&c, 0);
    static struct gsp_buf s1[900];
    for (n = 0; n < 900 && !gsp_mem_alloc(c.m, MB, GSP_VRAM, 0, &s1[n]);) n++;
    CHECK(n > 700 && n < 900, "%d: %s", n, gsp_why(c.g));
    for (int i = 0; i < n; i += 2) CHECK(!gsp_mem_free(c.m, &s1[i]), "%s", gsp_why(c.g));
    CHECK(!gsp_mem_alloc(c.m, 20 * MB, GSP_VRAM, 0, &x) && x.size == 20 * MB && x.nseg >= 10, "%s", gsp_why(c.g)), there(&c, &x, PG);
    CHECK(gsp_mem_alloc(c.m, 20 * MB, GSP_VRAM | GSP_WHOLE, 0, &b[0]) == -1, "20 MB in one piece?"), gsp_mem_free(c.m, &x);
    for (int i = 0; i < n; i++) CHECK(!gsp_mem_free(c.m, &s1[i]), "%s", gsp_why(c.g));
    end(&c, 1);
    /* a card without memory that can be used */
    for (int i = 0; i < 2; i++) {
        char why[256] = "";
        memset(&c, 0, sizeof c), c.f = fake_new();
        fake_set(c.f, "fault", i ? FAKE_ODD_REGIONS : 0), fake_bus(c.f, &c.b);
        if (!i) c.b.vram = 0;
        c.g = gsp_start(&c.b, dir, why);
        CHECK(c.g && !gsp_mem_open(c.g) && !strcmp(gsp_why(c.g), i ? "the firmware's list of the card's memory makes no sense" : "the card's memory (BAR1) cannot be reached"), "%s", c.g ? gsp_why(c.g) : why);
        end(&c, 1);
    }
}

int memory(const char *dir)
{
    int was = bad;
    seed = 7;
#define SAY(what) printf("%s t_gsp: memory: " what "\n", bad > was ? "FAIL" : "ok"), was = bad
    ranges(), SAY("which parts are free");
    many(dir, 4096, 256, 0, 0), many(dir, 3000, 3000, 0, 1), many(dir, 3500, 64, 1, 1), SAY("buffers of all kinds and sizes");
    by_hand(dir), spaces(dir), SAY("pages, one by one");
    lent(dir), SAY("somebody else's, and the card's twice");
    trouble(dir), SAY("none left, or none at all");
    return bad;
}

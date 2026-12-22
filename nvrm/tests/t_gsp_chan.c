/* tests/t_gsp_chan.c: channels (gsp_chan.c) on the card that is not there: the golden image, copies, a kernel, more work than
   the rings hold, and what goes wrong. Part of t_gsp. */
#include "fakecard.h"
#include "../gsp_vadd.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef gsp_u8 u8;
typedef gsp_u32 u32;
typedef gsp_u64 u64;
static int bad;
#define CHECK(c, ...) do { if (!(c)) printf("FAIL %s:%d: ", __FILE__, __LINE__), printf(__VA_ARGS__), printf("\n"), bad++; } while (0)

struct at { struct fake *f; struct gsp *g; struct gsp_gpu *u; struct gsp_mem *m; struct gsp_bus b; char why[256]; };
static int start(struct at *t, const char *dir, const char *set, u32 v)
{
    memset(t, 0, sizeof *t);
    t->f = fake_new(), fake_set(t->f, "vram", 16384), fake_code(t->f, vadd_code, sizeof vadd_code, FAKE_VADD);
    if (set) fake_set(t->f, set, v);
    fake_bus(t->f, &t->b);
    if (!(t->g = gsp_start(&t->b, dir, t->why))) return printf("FAIL start: %s\n", t->why), bad++, -1;
    return 0;
}
static int ready(struct at *t, const char *dir, const char *set, u32 v)
{
    if (start(t, dir, set, v)) return -1;
    t->u = gsp_open(t->g);
    CHECK(t->u, "%s %u: %s", set ? set : "", v, gsp_why(t->g));
    if (t->u) t->m = gsp_gpu_mem(t->u);
    return t->u ? 0 : -1;
}
static void end(struct at *t)
{
    if (t->u) CHECK(!gsp_shut(t->u), "shut: %s", gsp_why(t->g));
    if (t->g) CHECK(fake_get(t->f, "objects") == 0, "%d objects are left", fake_get(t->f, "objects"));
    if (t->g) CHECK(!gsp_stop(t->g, t->why), "stop: %s", t->why);
    bad += fake_get(t->f, "bad"), fake_del(t->f);
}
static float *floats(struct gsp_buf *b) { return b->cpu; }
static struct gsp_launch vadd(u64 code, void *p, u64 a, u64 b, u64 c, u32 n, u32 block)
{
    struct gsp_launch l = {code, sizeof vadd_code, VADD_REGS, 0, 0, {(n + block - 1) / block, 1, 1}, {block, 1, 1}, p, 28};
    u64 v[3] = {a, b, c};
    memcpy(p, v, 24), memcpy((char *)p + 24, &n, 4);
    return l;
}
/* Two arrays go to the card's own memory, are added there, and the sum comes back; the computer waits only at the end */
static void sum(struct at *t, u32 n, int rounds)
{
    struct gsp_buf h, v, code;
    u8 p[28];
    u64 all = ((u64)n * 4 + 4095) & ~4095ull;
    int e = gsp_mem_alloc(t->m, 3 * all, GSP_HOST, 0, &h) || gsp_mem_alloc(t->m, 3 * all, GSP_VRAM, 0, &v) || gsp_mem_alloc(t->m, sizeof vadd_code + 4096, GSP_VRAM_SEEN, 0, &code);
    CHECK(!e, "memory: %s", gsp_why(t->g));
    if (e) return;
    memcpy(code.cpu, vadd_code, sizeof vadd_code);
    float *a = floats(&h), *b = (float *)((char *)h.cpu + all), *c = (float *)((char *)h.cpu + 2 * all);
    for (int r = 0; r < rounds && !e; r++) {
        for (u32 i = 0; i < n; i++) a[i] = (float)i, b[i] = (float)(r * 1000 + 1), c[i] = -1;
        struct gsp_launch l = vadd(code.va, p, v.va, v.va + all, v.va + 2 * all, n, 128);
        l.shared = r % 2 ? 5000 : 0, l.regs -= (u32)r; /* (they are in eights) */
        e = gsp_copy(t->u, v.va, h.va, 2 * all) || gsp_launch(t->u, &l) || gsp_copy(t->u, h.va + 2 * all, v.va + 2 * all, all) || gsp_wait(t->u, 1000000);
        CHECK(!e, "round %d: %s", r, gsp_why(t->g));
        u32 wrong = 0;
        for (u32 i = 0; i < n; i++) wrong += c[i] != (float)i + (float)(r * 1000 + 1);
        CHECK(!wrong, "round %d: %u of %u sums are wrong", r, wrong, n);
    }
    CHECK(!gsp_mem_free(t->m, &h) && !gsp_mem_free(t->m, &v) && !gsp_mem_free(t->m, &code), "free: %s", gsp_why(t->g));
}
static void works(const char *dir, const char *set, u32 v)
{
    struct at t;
    if (!ready(&t, dir, set, v)) {
        u64 left, all, now;
        gsp_mem_left(t.m, &left, &all);
        CHECK(fake_get(t.f, "golden") == 1, "there is no golden image");
        sum(&t, 5000, 3);
        CHECK(fake_get(t.f, "launches") == 3 && fake_get(t.f, "copies") == 6, "%d launches, %d copies", fake_get(t.f, "launches"), fake_get(t.f, "copies"));
        CHECK(!fake_get(t.f, "stops") && !gsp_stopped(t.g), "stopped");
        gsp_mem_left(t.m, &now, &all);
        CHECK(now == left, "%llu bytes less than before", left - now);
        if (set && !strcmp(set, "slow")) CHECK(fake_get(t.f, "waits") > 0, "no queue waited for the other");
    }
    end(&t);
}
/* More than the ring, the commands' buffer and the launches' slots hold, without waiting; each does one step of a chain */
static void many(const char *dir, int slow)
{
    enum { N = 3000 };
    struct at t;
    struct gsp_buf b, code;
    if (!ready(&t, dir, "slow", (u32)slow)) {
        int e = gsp_mem_alloc(t.m, (N + 2) * 4, GSP_VRAM_SEEN, 0, &b) || gsp_mem_alloc(t.m, 8192, GSP_VRAM_SEEN, 0, &code);
        float *p = floats(&b);
        memcpy(code.cpu, vadd_code, sizeof vadd_code);
        for (int i = 0; i < N + 2; i++) p[i] = i ? -1.0f : 1.0f;
        for (int i = 0; i < N && !e; i++) { /* p[i + 1] = p[i] + p[0], or a copy of p[i] */
            u8 q[28];
            struct gsp_launch l = vadd(code.va, q, b.va + 4 * (u64)i, b.va, b.va + 4 * (u64)i + 4, 1, 1);
            e = i % 3 ? gsp_launch(t.u, &l) : gsp_copy(t.u, b.va + 4 * (u64)i + 4, b.va + 4 * (u64)i, 4);
        }
        CHECK(!e && !gsp_wait(t.u, 10000000), "many: %s", gsp_why(t.g));
        float want = 1;
        int wrong = 0;
        for (int i = 0; i < N; i++) want += i % 3 != 0, wrong += p[i + 1] != want;
        CHECK(!wrong, "%d of %d steps are wrong", wrong, N);
        CHECK(fake_get(t.f, "bells") == N + 2, "%d times at the door", fake_get(t.f, "bells"));
        /* one queue alone, more than its commands' buffer holds */
        int had = fake_get(t.f, "copies");
        p[0] = 7, wrong = 0;
        u8 q[28]; /* (first something to wait for, which makes the commands longer) */
        struct gsp_launch l = vadd(code.va, q, b.va, b.va, b.va + 4 * (N + 1), 1, 1);
        e |= gsp_launch(t.u, &l);
        for (int i = 1; i <= N && !e; i++) e = gsp_copy(t.u, b.va + 4 * (u64)i, b.va, 4);
        CHECK(!e && !gsp_wait(t.u, 10000000), "copies: %s", gsp_why(t.g));
        for (int i = 1; i <= N; i++) wrong += p[i] != 7;
        CHECK(!wrong && fake_get(t.f, "copies") == had + N, "%d of %d copies are wrong, %d were made", wrong, N, fake_get(t.f, "copies") - had);
        fake_set(t.f, "dry", 1), e = gsp_copy(t.u, b.va, b.va, (9ull << 30) + (5 << 20)), e |= gsp_wait(t.u, 1000000), fake_set(t.f, "dry", 0);
        CHECK(!e && fake_get(t.f, "dry_mb") == 9 * 1024 + 5, "a long one: %d MB", fake_get(t.f, "dry_mb"));
        CHECK(!gsp_copy(t.u, b.va, b.va, 0) && !gsp_wait(t.u, 0), "nothing to do");
        CHECK(!gsp_mem_free(t.m, &b) && !gsp_mem_free(t.m, &code), "free");
    }
    end(&t);
}
/* What the caller asks for wrongly, the queues live on after; and what the card finds, they do not */
static void wrong(const char *dir)
{
    for (int k = 0; k < 6; k++) {
        struct at t;
        struct gsp_buf b;
        u8 p[28];
        if (ready(&t, dir, k & 1 ? "late" : "slow", 1)) { end(&t); continue; }
        CHECK(!gsp_mem_alloc(t.m, 8192, GSP_VRAM_SEEN, 0, &b), "memory");
        memcpy(b.cpu, vadd_code, sizeof vadd_code);
        const u64 none = 0x3000000000;
        struct gsp_launch l = vadd(b.va, p, b.va, b.va, b.va + 4096, 8, 8), x[11];
        for (int i = 0; i < 11; i++) x[i] = l;
        x[0].grid[1] = 0, x[1].block[2] = 0, x[2].block[0] = 1025, x[3].block[1] = 129, x[4].grid[2] = 65536, x[5].regs = 0, x[6].code += 64, x[7].nparams = 4097, x[8].shared = 100 << 10, x[9].regs = 257, x[10].block[1] = 8, x[10].block[2] = 17;
        for (int i = 0; i < 11; i++) CHECK(gsp_launch(t.u, &x[i]) == -1 && (strstr(gsp_why(t.g), i < 5 && i != 3 ? "a grid of" : "not a launch")), "launch %d: %s", i, gsp_why(t.g));
        CHECK(!gsp_launch(t.u, &l) && !gsp_wait(t.u, 1000000), "a right one after them: %s", gsp_why(t.g));
        int e = 0;
        if (k == 0) e = gsp_copy(t.u, none, b.va, 4096);
        if (k == 1) e = gsp_copy(t.u, b.va, none, 4096);
        if (k == 2) l.code = none, e = gsp_launch(t.u, &l);
        if (k == 3) l = vadd(b.va, p, b.va, none, b.va, 8, 8), e = gsp_launch(t.u, &l);
        if (k == 4) ((u32 *)b.cpu)[7] ^= 1, e = gsp_launch(t.u, &l); /* (no such program) */
        char say[64];
        snprintf(say, sizeof say, "0x%llx", k == 5 ? b.va : none);
        if (k == 5) { /* (it was there, the card has looked, and it is gone) */
            u64 was = b.va;
            CHECK(!gsp_mem_free(t.m, &b), "free");
            e = gsp_copy(t.u, was, was, 4);
        }
        CHECK(!e && gsp_wait(t.u, 1000000) == -1, "%d: nothing is said", k);
        CHECK(strstr(gsp_why(t.g), "was stopped: ") && strstr(gsp_why(t.g), k == 4 ? "error 13" : say), "%d: %s", k, gsp_why(t.g));
        CHECK(gsp_stopped(t.g) && gsp_stopped(t.g)->type == (k == 4 ? 13 : 31), "%d: not stopped", k);
        CHECK(strstr(fake_said(t.f), "was stopped: error"), "it said: %s", fake_said(t.f));
        CHECK(gsp_copy(t.u, b.va, b.va, 4) == -1 && gsp_launch(t.u, &l) == -1 && strstr(gsp_why(t.g), "were stopped"), "%d: it goes on: %s", k, gsp_why(t.g));
        CHECK(!gsp_mem_free(t.m, &b), "free");
        end(&t);
    }
}
/* The channels that nvrm.c fills itself: as many as there can be, what of them there is not, and work on each */
static int say_done(struct at *t, struct gsp_ring *r, struct gsp_buf *b, u32 v) /* the channel writes v at the end of b */
{
    u32 *w = b->cpu, n = 0, *to = (u32 *)((char *)b->cpu + 4096);
    u64 va = b->va + 4096;
    int copies = r->engine != 1;
    if (copies || v & 1) w[n++] = 2u << 28 | 1 << 16 | (copies ? 4 : 1) << 13, w[n++] = copies ? GSP_COPY_B : GSP_COMPUTE_B; /* (its engine) */
    w[n++] = 2u << 28 | 5 << 16 | 0x5c >> 2, w[n++] = (u32)va, w[n++] = (u32)(va >> 32), w[n++] = v, w[n++] = 0, w[n++] = 1 | 1 << 20 | 1 << 24;
    u32 at = *r->put;
    r->ring[at] = GSP_ENTRY(b->va, n), *r->put = at + 1;
    t->b.wr(t->b.at, GSP_DOORBELL, r->token);
    return *to != v;
}
static void rings(const char *dir)
{
    struct at t;
    struct gsp_buf b;
    struct gsp_ring r[33];
    if (start(&t, dir, 0, 0)) return;
    t.u = gsp_open_bare(t.g);
    CHECK(t.u, "bare: %s", gsp_why(t.g));
    if (t.u) {
        const struct gsp_shape *s = gsp_gpu_shape(t.u);
        CHECK(s->sm_version == 0xa04 && s->gpcs == 3 && s->tpc_per_gpc == 5 && s->sm_per_tpc == 2 && s->warps_per_sm == 24 && s->sms == 26, "%u SMs", s->sms);
        t.m = gsp_gpu_mem(t.u);
        CHECK(!gsp_mem_alloc(t.m, 8192, GSP_HOST, 0, &b), "memory");
        CHECK(gsp_ring(t.u, 2, &r[0]) == -1 && strstr(gsp_why(t.g), "no engine 2"), "2: %s", gsp_why(t.g));
        CHECK(gsp_ring(t.u, GSP_COPY0 + 1, &r[0]) == -1 && strstr(gsp_why(t.g), "takes turns"), "10: %s", gsp_why(t.g));
        CHECK(gsp_ring(t.u, GSP_COPY9, &r[0]) == -1 && strstr(gsp_why(t.g), "no copy engine 9"), "18: %s", gsp_why(t.g));
        int n = 0, objects = fake_get(t.f, "objects");
        fake_set(t.f, "fault", FAKE_NO_CHANNEL);
        CHECK(gsp_ring(t.u, GSP_KERNELS, &r[0]) == -1 && fake_get(t.f, "objects") == objects, "a channel that there is not: %s", gsp_why(t.g));
        fake_set(t.f, "fault", 0);
        static const int what[] = {GSP_KERNELS, GSP_COPIES, GSP_COPY0 + 2, GSP_KERNELS, GSP_KERNELS, GSP_COPY0 + 4, GSP_COPY0 + 2};
        for (; n < 7; n++) {
            CHECK(!gsp_ring(t.u, what[n], &r[n]), "ring %d: %s", n, gsp_why(t.g));
            if (n == 2) CHECK(!say_done(&t, &r[n], &b, 77), "a copy engine by itself does nothing");
            if (n == 3) {
                CHECK(!gsp_run(t.u), "run: %s", gsp_why(t.g)); /* the later ones run at once */
                CHECK(!say_done(&t, &r[0], &b, 1) && !say_done(&t, &r[3], &b, 3), "the kernels' channels do nothing");
            }
            for (int i = 0; i < n; i++) CHECK(r[i].token != r[n].token && r[i].ring != r[n].ring, "channels %d and %d are one", i, n);
        }
        for (int i = 4; i < 7; i++) CHECK(!say_done(&t, &r[i], &b, 11 + 2 * (u32)i), "channel %d does nothing", i);
        CHECK(r[2].engine == 11 && r[5].engine == 13 && r[0].engine == 1 && r[1].engine == 1, "engines");
        fake_set(t.f, "fault", FAKE_NO_CHANNEL), objects = fake_get(t.f, "objects");
        CHECK(gsp_ring(t.u, GSP_KERNELS, &r[n]) == -1 && fake_get(t.f, "objects") == objects, "its context is left: %d", fake_get(t.f, "objects") - objects);
        u64 left, all, now;
        gsp_mem_left(t.m, &left, &all), fake_set(t.f, "fault", FAKE_NO_COMPUTE);
        CHECK(gsp_ring(t.u, GSP_KERNELS, &r[n]) == -1 && strstr(gsp_why(t.g), "the compute engine") && fake_get(t.f, "objects") == objects, "the channel is left: %s", gsp_why(t.g));
        gsp_mem_left(t.m, &now, &all);
        CHECK(now == left, "%llu bytes are left", left - now);
        fake_set(t.f, "fault", 0);
        for (; n < 32; n++) CHECK(!gsp_ring(t.u, GSP_COPIES, &r[n]), "ring %d: %s", n, gsp_why(t.g));
        CHECK(gsp_ring(t.u, GSP_COPIES, &r[n]) == -1 && strstr(gsp_why(t.g), "32 channels already"), "33: %s", gsp_why(t.g));
        CHECK(!gsp_halt(t.u) && !gsp_mem_free(t.m, &b) && !gsp_halt(t.u), "halt: %s", gsp_why(t.g));
    }
    end(&t);
}
/* What goes wrong while they are made, and a card that does nothing: all is given back, and the firmware can be stopped */
static void faults(const char *dir)
{
    static const struct { int fault; const char *why; } t[] = {
        {FAKE_NO_GOLDEN, "the golden image: the firmware refuses: status 0x65"}, {FAKE_NO_STATE, "state 5 of the graphics engine: 4294967295 bytes"},
        {FAKE_NO_CHANNEL, "a channel: the firmware refuses: status 0x51"}, {FAKE_HANGS, "the compute channel: 0 of 1 done after 2000 ms"}
    };
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) {
        struct at a;
        if (!start(&a, dir, 0, 0)) {
            fake_set(a.f, "fault", (u32)t[i].fault);
            struct gsp_gpu *u = gsp_open(a.g);
            CHECK(!u && strstr(gsp_why(a.g), t[i].why), "%s: %s", t[i].why, u ? "it works" : gsp_why(a.g));
            fake_set(a.f, "fault", 0);
            a.u = gsp_open(a.g); /* (and again) */
            CHECK(a.u, "after %s: %s", t[i].why, gsp_why(a.g));
            if (a.u) a.m = gsp_gpu_mem(a.u), sum(&a, 100, 1);
        }
        end(&a);
    }
    for (u32 n = 1; n < 40; n += n < 24 ? 1 : 5) { /* the computer's memory ends: at some place in between */
        struct at a;
        if (!start(&a, dir, 0, 0)) {
            fake_set(a.f, "full", n);
            a.u = gsp_open(a.g);
            if (!a.u) CHECK(strstr(gsp_why(a.g), "of the computer's memory"), "%u pages: %s", n, gsp_why(a.g));
            else CHECK(n > 34, "with %u pages", n);
            fake_set(a.f, "full", 0);
        }
        end(&a);
    }
}
/* what the firmware is told until the golden image is there */
int told_golden(const char *dir, const char *log)
{
    struct at t;
    if (!start(&t, dir, "vram", 32768)) {
        fake_set(t.f, "calls", 1), fake_log(t.f, log);
        t.u = gsp_open(t.g);
        CHECK(t.u, "%s", gsp_why(t.g));
    }
    end(&t);
    return bad;
}
int channels(const char *dir)
{
    works(dir, 0, 0), works(dir, "slow", 1), works(dir, "late", 1), works(dir, "scatter", 1), works(dir, "regions", 1), works(dir, "many", 1), works(dir, "window", 64);
    many(dir, 0), many(dir, 1);
    wrong(dir), faults(dir), rings(dir);
    if (!bad) printf("ok t_gsp: channels: copies and a kernel, one after the other; 11 launches that are none; 6 errors that stop them; 4 failures and no memory on the way; 32 channels of three kinds\n");
    return bad;
}

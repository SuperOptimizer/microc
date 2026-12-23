/* nvrmtool.c - the RM back end's own tool (for testing; not part of the run time):
     nvrmtool cubin IN.ptx OUT.cubin   PTX to a cubin by our own SASS (sass/px_*: no ptxas), sm_120
     nvrmtool info [GPU]               what nvrm_open finds
     nvrmtool run CUBIN [N] [GPU]      the spike: vadd and empty (cuda/nvrm/t/vadd.cu) of CUBIN through our own RM
                                       path: vadd's result checked (buffers in VRAM the CPU maps, in host memory,
                                       and in VRAM filled by the copy engine), then launch and sync costs
   Build (Linux, no NVIDIA headers or libraries):
     cc -O2 -o nvrmtool cuda/nvrm/nvrmtool.c cuda/nvrm/nvrm.c sass/{sass,sasstab,sasstab89,cubin,pass,roles,flow,sched,
        schedtab,schedtab89,schedtab86,pxpass,px_parse,px_isel,px_ra,px_asm,px_cc,px_elf,px_sm8x,px_super}.c */
#define _GNU_SOURCE
#include "nvrm.h"
#ifndef NVRM_SASS_DIR /* (sassy's sources: see nvrm.c's NVRM_CUBIN_H) */
#include "../sass/px_elf.h"
#include "../sass/sass.h"
#else
#define NVRM_STR_(x) #x
#define NVRM_STR(x) NVRM_STR_(x)
#include NVRM_STR(NVRM_SASS_DIR/px_elf.h)
#include NVRM_STR(NVRM_SASS_DIR/sass.h)
#endif
int perf_remark_mcc(void) { return 0; } /* (sassy asks: 0 outside mcc, as in the run time) */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <dlfcn.h>

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static void *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    long sz;
    char *b;
    if (!f)
        return 0;
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc(sz + 1);
    if (fread(b, 1, sz, f) != (size_t)sz) {
        fclose(f);
        free(b);
        return 0;
    }
    b[sz] = 0;
    fclose(f);
    *n = sz;
    return b;
}

static int open_dev(int gpu, struct nvrm_dev **d)
{
    char why[256] = "";
    double t0 = now();
    if (nvrm_open(gpu, d, why)) {
        fprintf(stderr, "nvrmtool: open: %s\n", why);
        return -1;
    }
    printf("nvrm_open                 %9.3f ms  %s\n", (now() - t0) * 1e3, nvrm_desc(*d));
    {
        int sms, bus, dv, dom, bw, l2;
        nvrm_u64 tot = 0, fr = 0;
        nvrm_props(*d, &sms, &bus, &dv, &dom, &bw, &l2);
        nvrm_mem_info(*d, &tot, &fr);
        printf("  %s: %d SMs, PCI %04x:%02x:%02x, %d-bit memory, L2 %d KiB, %llu of %llu MiB free\n", nvrm_name(*d), sms, dom, bus,
               dv, bw, l2 >> 10, fr >> 20, tot >> 20);
    }
    return 0;
}

static int check(const float *c, int n, const char *what)
{
    int i;
    for (i = 0; i < n; i++)
        if (c[i] != 3.0f * i + 1)
            break;
    printf("vadd, %-19s %s (%d of %d right)\n", what, i == n ? "ok" : "WRONG", i, n);
    return i == n ? 0 : 1;
}

static int run(const char *path, int N, int gpu)
{
    struct nvrm_dev *d;
    struct nvrm_kernel *kv, *ke;
    size_t len;
    void *img = slurp(path, &len);
    char why[256] = "";
    int n = 1 << 20, i, bad = 0;
    unsigned grid[3] = {(unsigned)n / 256, 1, 1}, block[3] = {256, 1, 1}, g1[3] = {1, 1, 1}, b32[3] = {32, 1, 1};
    nvrm_u64 va, vb, vc, ha, hb, hc, da, db, dc, v;
    float *a, *b, *c, *x, *y, *z;
    struct { nvrm_u64 a, b, c; int n; } prm;
    nvrm_u64 zero = 0;
    double t0, t1;
    if (!img)
        return fprintf(stderr, "nvrmtool: %s: cannot read\n", path), 1;
    if (open_dev(gpu, &d))
        return 1;
    t0 = now();
    kv = nvrm_load(d, img, len, "vadd", why);
    ke = kv ? nvrm_load(d, img, len, "empty", why) : 0;
    if (!ke)
        return fprintf(stderr, "nvrmtool: load: %s\n", why), 1;
    printf("nvrm_load x2              %9.3f ms (%zu bytes)\n", (now() - t0) * 1e3, len);
    /* 1: buffers in VRAM the CPU maps */
    a = nvrm_alloc(d, n * 4, NVRM_VRAM_MAPPED, &va);
    b = nvrm_alloc(d, n * 4, NVRM_VRAM_MAPPED, &vb);
    c = nvrm_alloc(d, n * 4, NVRM_VRAM_MAPPED, &vc);
    x = nvrm_alloc(d, n * 4, NVRM_HOST, &ha);
    y = nvrm_alloc(d, n * 4, NVRM_HOST, &hb);
    z = nvrm_alloc(d, n * 4, NVRM_HOST, &hc);
    nvrm_alloc(d, n * 4, NVRM_VRAM, &da);
    nvrm_alloc(d, n * 4, NVRM_VRAM, &db);
    nvrm_alloc(d, n * 4, NVRM_VRAM, &dc);
    if (!a || !b || !c || !x || !y || !z || !da || !db || !dc)
        return fprintf(stderr, "nvrmtool: alloc failed\n"), 1;
    for (i = 0; i < n; i++)
        a[i] = x[i] = i, b[i] = y[i] = 2 * i + 1, c[i] = z[i] = -1;
    prm.a = va, prm.b = vb, prm.c = vc, prm.n = n;
    nvrm_launch(d, kv, grid, block, &prm, 28);
    if (nvrm_wait(d, nvrm_submit(d), 10000))
        return fprintf(stderr, "nvrmtool: vadd (vram) timed out; semaphore %llu\n", nvrm_done(d)), 1;
    bad |= check(c, n, "VRAM (CPU-mapped)");
    /* 2: in host memory */
    prm.a = ha, prm.b = hb, prm.c = hc;
    nvrm_launch(d, kv, grid, block, &prm, 28);
    if (nvrm_wait(d, nvrm_submit(d), 10000))
        return fprintf(stderr, "nvrmtool: vadd (host) timed out\n"), 1;
    bad |= check(z, n, "host memory");
    /* 3: VRAM by the copy engine: host -> VRAM, vadd, VRAM -> host */
    memset(z, 0xff, n * 4);
    nvrm_copy(d, da, ha, n * 4);
    v = nvrm_copy(d, db, hb, n * 4);
    if (nvrm_copy_wait(d, v, 10000))
        return fprintf(stderr, "nvrmtool: copy engine timed out\n"), 1;
    prm.a = da, prm.b = db, prm.c = dc;
    nvrm_launch(d, kv, grid, block, &prm, 28);
    if (nvrm_wait(d, nvrm_submit(d), 10000))
        return fprintf(stderr, "nvrmtool: vadd (vram) timed out\n"), 1;
    if (nvrm_copy_wait(d, nvrm_copy(d, hc, dc, n * 4), 10000))
        return fprintf(stderr, "nvrmtool: copy back timed out\n"), 1;
    bad |= check(z, n, "VRAM (copy engine)");
    if (bad)
        return 1;
    /* timings (the empty kernel, 1 block of 32) */
    for (i = 0; i < 100; i++) {
        nvrm_launch(d, ke, g1, b32, &zero, 8);
        if (nvrm_wait(d, v = nvrm_submit(d), 10000))
            return fprintf(stderr, "nvrmtool: empty launch %d timed out: semaphore %llu of %llu\n", i, nvrm_done(d), v), 1;
    }
    t0 = now();
    for (i = 0; i < N; i++) {
        nvrm_launch(d, ke, g1, b32, &zero, 8);
        v = nvrm_submit(d);
    }
    t1 = now();
    printf("launch+submit (queued)    %9.3f us each (%d; one GPFIFO entry and doorbell each)\n", (t1 - t0) * 1e6 / N, N);
    nvrm_wait(d, v, 10000);
    t1 = now();
    printf("  ..all %d done           %9.3f us each (GPU-bound rate)\n", N, (t1 - t0) * 1e6 / N);
    t0 = now();
    for (i = 0; i < N; i++)
        nvrm_launch(d, ke, g1, b32, &zero, 8);
    t1 = now();
    printf("launch into one batch     %9.3f us each (%d chained QMDs, one submit)\n", (t1 - t0) * 1e6 / N, N);
    t0 = now();
    v = nvrm_submit(d);
    nvrm_wait(d, v, 10000);
    t1 = now();
    printf("  ..submit to all done    %9.3f us each (GPU time of the batch)\n", (t1 - t0) * 1e6 / N);
    {
        void (*f)(const char *, unsigned, unsigned, int) = (void (*)(const char *, unsigned, unsigned, int))dlsym(RTLD_DEFAULT, "ioctlspy_dump_qmds");
        if (f)
            f("nvrm", 32, 1, 3);
    }
    {
        /* graphs: N empty launches captured, replayed 20 times back to back; then a vadd graph checked */
        struct nvrm_graph *g = nvrm_graph_begin(d, N);
        double tr;
        if (!g)
            return fprintf(stderr, "nvrmtool: graph: %s\n", why), 1;
        t0 = now();
        for (i = 0; i < N; i++)
            nvrm_launch(d, ke, g1, b32, &zero, 8);
        nvrm_graph_end(d, g);
        t1 = now();
        printf("graph of %d: capture      %9.3f ms\n", N, (t1 - t0) * 1e3);
        nvrm_wait(d, nvrm_graph_launch(d, g), 10000);
        t0 = now();
        v = nvrm_graph_launch(d, g);
        tr = now() - t0;
        nvrm_wait(d, v, 10000);
        t1 = now();
        printf("graph replay (host)       %9.3f us per graph (one GPFIFO entry, one doorbell)\n", tr * 1e6);
        printf("  ..one replay (GPU)      %9.3f us per graph, %.3f us per kernel\n", (t1 - t0) * 1e6, (t1 - t0) * 1e6 / N);
        t0 = now();
        for (i = 0; i < 20; i++)
            v = nvrm_graph_launch(d, g);
        nvrm_wait(d, v, 20000);
        t1 = now();
        printf("  ..20 replays (GPU)      %9.3f us per graph, %.3f us per kernel (each replay waits for the last: one command buffer)\n",
               (t1 - t0) * 1e6 / 20, (t1 - t0) * 1e6 / 20 / N);
        g = nvrm_graph_begin(d, 4);
        prm.a = ha, prm.b = hb, prm.c = hc;
        nvrm_launch(d, kv, grid, block, &prm, 28);
        nvrm_graph_end(d, g);
        for (i = 0; i < 3; i++) {
            memset(z, 0xff, n * 4);
            if (nvrm_wait(d, nvrm_graph_launch(d, g), 10000))
                return fprintf(stderr, "nvrmtool: vadd graph timed out\n"), 1;
            if (check(z, n, "graph replay"))
                return 1;
        }
    }
    t0 = now();
    for (i = 0; i < 1000; i++) {
        nvrm_launch(d, ke, g1, b32, &zero, 8);
        nvrm_wait(d, nvrm_submit(d), 10000);
    }
    t1 = now();
    printf("launch+sync round trip    %9.3f us\n", (t1 - t0) * 1e6 / 1000);
    t0 = now();
    for (i = 0; i < 10000; i++)
        nvrm_wait(d, v, 10000);
    t1 = now();
    printf("sync, idle (poll)         %9.3f us\n", (t1 - t0) * 1e6 / 10000);
    /* copy engine bandwidth, VRAM to VRAM */
    {
        nvrm_u64 s, t;
        size_t sz = (size_t)1 << 30;
        if (nvrm_alloc(d, sz, NVRM_VRAM, &s), nvrm_alloc(d, sz, NVRM_VRAM, &t), s && t) {
            nvrm_copy_wait(d, nvrm_copy(d, t, s, sz), 10000);
            t0 = now();
            for (i = 0; i < 10; i++)
                v = nvrm_copy(d, t, s, sz);
            nvrm_copy_wait(d, v, 20000);
            t1 = now();
            printf("copy engine 1 GiB DtoD    %9.1f GB/s (read+write), P%d after\n", 2.0 * 10 * sz / (t1 - t0) / 1e9, nvrm_pstate(d));
        }
    }
    nvrm_close(d);
    return 0;
}

/* prof FILE [N]: an NVRM_PROF file summed by kernel - launches, total, mean, min and max time, share of the GPU time -
   the N (20) that took the most, then the total */
struct pk { char *name; long long n; double tot, mn, mx; char cfg[64]; };
static int pk_cmp(const void *a, const void *b)
{
    const struct pk *x = a, *y = b;
    return x->tot < y->tot ? 1 : x->tot > y->tot ? -1 : 0;
}
static int prof_summary(const char *path, int top)
{
    FILE *f = fopen(path, "r");
    static char line[4096];
    struct pk *k = 0;
    int nk = 0, cap = 0, i;
    double all = 0, span0 = -1, span1 = 0;
    long long nl = 0;
    if (!f)
        return fprintf(stderr, "nvrmtool prof: %s: %s\n", path, strerror(errno)), 1;
    while (fgets(line, sizeof line, f)) {
        char *fld[9], *s = line;
        int nf = 0;
        while (nf < 9 && s) {
            fld[nf++] = s;
            s = strchr(s, '\t');
            if (s)
                *s++ = 0;
        }
        if (nf < 9 || !strcmp(fld[0], "dev"))
            continue;
        double st = atof(fld[7]), ns = atof(fld[8]);
        nl++, all += ns;
        if (span0 < 0 || st < span0)
            span0 = st;
        if (st + ns > span1)
            span1 = st + ns;
        for (i = 0; i < nk && strcmp(k[i].name, fld[1]); i++)
            ;
        if (i == nk) {
            if (nk == cap)
                k = realloc(k, (cap = cap ? 2 * cap : 256) * sizeof *k);
            memset(&k[nk], 0, sizeof *k);
            k[nk].name = strdup(fld[1]), k[nk].mn = ns;
            snprintf(k[nk].cfg, sizeof k[nk].cfg, "%s x %s, %s regs", fld[2], fld[3], fld[5]);
            nk++;
        }
        k[i].n++, k[i].tot += ns;
        if (ns < k[i].mn)
            k[i].mn = ns;
        if (ns > k[i].mx)
            k[i].mx = ns;
    }
    fclose(f);
    qsort(k, nk, sizeof *k, pk_cmp);
    printf("%lld launches of %d kernels: %.3f ms on the GPU over %.3f ms\n", nl, nk, all / 1e6, span1 > span0 ? (span1 - span0) / 1e6 : 0);
    printf("%6s %8s %10s %10s %10s %10s  %s\n", "share", "launches", "total ms", "mean us", "min us", "max us", "kernel (first grid x block, regs)");
    for (i = 0; i < nk && i < top; i++)
        printf("%5.1f%% %8lld %10.3f %10.2f %10.2f %10.2f  %s (%s)\n", all > 0 ? 100 * k[i].tot / all : 0, k[i].n, k[i].tot / 1e6,
               k[i].tot / k[i].n / 1e3, k[i].mn / 1e3, k[i].mx / 1e3, k[i].name, k[i].cfg);
    return 0;
}

/* hostmax [GB] [N]: host allocations of GB (1) each, up to N (64): how many the GPU maps before one is refused, and why */
static int hostmax(int gb, int n)
{
    char why[256] = "";
    struct nvrm_dev *d = 0;
    nvrm_u64 va;
    int i;
    if (nvrm_open(0, &d, why) || !d)
        return fprintf(stderr, "nvrmtool hostmax: %s\n", why), 1;
    for (i = 0; i < n; i++)
        if (!nvrm_alloc(d, (size_t)gb << 30, NVRM_HOST, &va))
            break;
    printf("hostmax: %d of %d allocations of %d GB mapped (%d GB)\n", i, n, gb, i * gb);
    return 0;
}

/* hostcheck [GB]: one host allocation of GB (40), every 256 MB of it read and written by the copy engine through its GPU
   mapping (64 KB of a pattern to VRAM and back to the next 64 KB), checked: a buffer of pieces of every kind (alloc_h) */
static int hostcheck(int gb)
{
    char why[256] = "";
    struct nvrm_dev *d = 0;
    nvrm_u64 va, dv;
    unsigned char *h;
    const nvrm_u64 sz = (nvrm_u64)gb << 30, step = 256ull << 20, n = 64u << 10;
    nvrm_u64 off;
    long bad = 0, done = 0;
    double t0;
    if (nvrm_open(0, &d, why) || !d)
        return fprintf(stderr, "nvrmtool hostcheck: %s\n", why), 1;
    t0 = now();
    dv = 0;
    if (!(h = nvrm_alloc(d, (size_t)sz, NVRM_HOST, &va)) || (nvrm_alloc(d, (size_t)n, NVRM_VRAM, &dv), !dv))
        return printf("hostcheck: %d GB refused\n", gb), 1;
    printf("hostcheck: %d GB mapped in %.2f s\n", gb, now() - t0);
    for (off = 0; off + 2 * n <= sz; off += step) {
        nvrm_u64 i;
        for (i = 0; i < n; i++)
            h[off + i] = (unsigned char)(i * 7 + (off >> 20)), h[off + n + i] = 0;
        if (nvrm_copy_wait(d, nvrm_copy(d, dv, va + off, n), 5000) || nvrm_copy_wait(d, nvrm_copy(d, va + off + n, dv, n), 5000))
            return printf("hostcheck: copy at +%llu MB timed out\n", (unsigned long long)(off >> 20)), 1;
        for (i = 0; i < n; i++)
            bad += h[off + n + i] != (unsigned char)(i * 7 + (off >> 20));
        done++;
    }
    printf("hostcheck: %ld places of %d GB, %ld bytes wrong: %s\n", done, gb, bad, bad ? "FAIL" : "ok");
    nvrm_free(d, va);
    return bad != 0;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "hostcheck"))
        return hostcheck(argc >= 3 ? atoi(argv[2]) : 40);
    if (argc >= 2 && !strcmp(argv[1], "hostmax"))
        return hostmax(argc >= 3 ? atoi(argv[2]) : 1, argc >= 4 ? atoi(argv[3]) : 64);
    if (argc >= 3 && !strcmp(argv[1], "prof"))
        return prof_summary(argv[2], argc >= 4 ? atoi(argv[3]) : 20);
    setvbuf(stdout, 0, _IOLBF, 0);
    if (argc >= 4 && !strcmp(argv[1], "cubin")) {
        size_t n, olen;
        char *ptx = slurp(argv[2], &n), why[256] = "";
        const char *t[1];
        unsigned char *out;
        FILE *f;
        if (!ptx)
            return fprintf(stderr, "nvrmtool: %s: cannot read\n", argv[2]), 1;
        t[0] = ptx;
        sass_set_sm(120);
        if (px_cubin(t, 1, &out, &olen, 0, why) < 0)
            return fprintf(stderr, "nvrmtool: %s\n", why), 1;
        f = fopen(argv[3], "wb");
        if (!f || fwrite(out, 1, olen, f) != olen)
            return fprintf(stderr, "nvrmtool: %s: cannot write\n", argv[3]), 1;
        fclose(f);
        printf("%s: %zu bytes\n", argv[3], olen);
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "info")) {
        struct nvrm_dev *d;
        nvrm_u64 a, b, v = 0;
        double t0;
        int i;
        if (open_dev(argc > 2 ? atoi(argv[2]) : 0, &d))
            return 1;
        /* (no kernel: the channels alone, a semaphore round trip and the copy engine) */
        t0 = now();
        for (i = 0; i < 1000; i++)
            if (nvrm_wait(d, nvrm_record(d, 0), 10000))
                return fprintf(stderr, "nvrmtool: the compute channel does not answer\n"), 1;
        printf("semaphore round trip      %9.3f us\n", (now() - t0) * 1e6 / 1000);
        if (nvrm_alloc(d, 256u << 20, NVRM_VRAM, &a), nvrm_alloc(d, 256u << 20, NVRM_VRAM, &b), a && b) {
            nvrm_copy_wait(d, nvrm_copy(d, b, a, 256u << 20), 5000);
            t0 = now();
            for (i = 0; i < 10; i++)
                v = nvrm_copy(d, b, a, 256u << 20);
            if (nvrm_copy_wait(d, v, 20000))
                return fprintf(stderr, "nvrmtool: the copy channel does not answer\n"), 1;
            printf("copy engine 256 MiB DtoD  %9.1f GB/s (read+write), P%d\n", 2.0 * 10 * (256u << 20) / (now() - t0) / 1e9, nvrm_pstate(d));
        }
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "run"))
        return run(argv[2], argc > 3 ? atoi(argv[3]) : 1000, argc > 4 ? atoi(argv[4]) : 0);
    fprintf(stderr, "usage: nvrmtool cubin IN.ptx OUT.cubin | info [GPU] | run CUBIN [N] [GPU] | prof NVRM_PROF-FILE [N]\n");
    return 2;
}

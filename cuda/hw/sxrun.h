/* sxrun.h - part of mod.c: MCUDA_SASS=auto / super, our own code superoptimised and chosen per kernel where it runs
 * (sass/px_super.c does the search; docs/sass-superopt.md).
 *
 * A kernel is searched at its first launch, on the program's own arguments, before the program's next step can
 * have captured it in a graph:
 *   - the allocations its arguments point into (cuMemGetAddressRange on every 8-byte word of its parameters) are
 *     hashed in 16 KB chunks on the device, the launch is run (the program's own, with the driver's code, timed),
 *     and hashed again: the chunks that changed are what it writes;
 *   - those chunks are kept (on the host) as the driver's answer. The candidates have to start from the state the
 *     program's launch started from: where every written chunk was zero before (a sum of atomics into a cleared
 *     buffer), each run clears them first; otherwise the kernel has to give the same bytes again on its own output
 *     (nothing it writes is read by it), which a second run of the driver's code checks; else nothing is tried;
 *   - every candidate's output is compared with our own baseline's, word for word, except where two runs of the
 *     baseline (or of the driver's code) disagree already (atomics' order), which need to be close as floats;
 *     the baseline is compared with the driver's answer the same way;
 *   - in the end the chunks get the driver's answer back, as if only the program's launch had run.
 * The choice (driver, own, or own superoptimised, with its cubin) is kept in mcuda's cache beside the driver's
 * cubin and read at the next load. A run that dies in a search leaves PATH.sxrun behind: that kernel is not
 * searched again (the driver's code), so a broken candidate costs one run, not every run. */
#include "../../sass/px_super.h"

/* 0 off, 1 auto (the fastest of the driver's, ours and ours superoptimised), 2 super (ours superoptimised,
   whatever the driver's is: for tests) */
static int sx_mode(void)
{
    static int m = -1;
    if (m < 0) {
        const char *e = getenv("MCUDA_SASS");
        m = e && !strcmp(e, "auto") ? 1 : e && !strcmp(e, "super") ? 2 : 0;
    }
    return m;
}

static double sx_envf(const char *name, double d)
{
    const char *e = getenv(name);
    return e && e[0] ? atof(e) : d;
}

#define SX_CHUNK 16384 /* bytes hashed as one */
#define SX_CW (SX_CHUNK / 4)

static const char sx_hash_ptx[] =
    ".version 8.0\n.target sm_80\n.address_size 64\n"
    ".visible .entry sxh(.param .u64 pb, .param .u64 pn, .param .u64 po)\n{\n"
    ".reg .u64 %d<16>;\n.reg .u32 %r<10>;\n.reg .pred %p<3>;\n"
    "ld.param.u64 %d1, [pb];\nld.param.u64 %d2, [pn];\nld.param.u64 %d3, [po];\n"
    "mov.u32 %r1, %ctaid.x;\nmov.u32 %r2, %tid.x;\ncvt.u64.u32 %d4, %r1;\nshl.b64 %d5, %d4, 12;\nmov.u64 %d10, 0;\nmov.u32 %r3, %r2;\n"
    "L1:\nsetp.ge.u32 %p1, %r3, 4096;\n@%p1 bra L2;\ncvt.u64.u32 %d6, %r3;\nadd.u64 %d7, %d5, %d6;\nsetp.ge.u64 %p2, %d7, %d2;\n@%p2 bra L2;\n"
    "shl.b64 %d8, %d7, 2;\nadd.u64 %d8, %d1, %d8;\nld.global.u32 %r4, [%d8];\nmul.lo.u32 %r5, %r3, -1640531527;\nxor.b32 %r6, %r4, %r5;\n"
    "cvt.u64.u32 %d9, %r6;\nadd.u64 %d9, %d9, 7145821415014801433;\nmul.lo.u64 %d9, %d9, -7046029254386353131;\nshr.u64 %d11, %d9, 29;\n"
    "xor.b64 %d9, %d9, %d11;\nadd.u64 %d10, %d10, %d9;\nadd.u32 %r3, %r3, 256;\nbra L1;\n"
    "L2:\nshl.b64 %d12, %d4, 3;\nadd.u64 %d12, %d3, %d12;\natom.global.add.u64 %d13, [%d12], %d10;\nret;\n}\n";

static u64 sx_zhash(size_t words)
{
    u64 s = 0, m;
    unsigned i;
    for (i = 0; i < words && i < SX_CW; i++) {
        m = (u64)(i * 0x9E3779B9u);
        m += 0x632BE59BD9B4E019ull;
        m *= 0x9E3779B97F4A7C15ull;
        m ^= m >> 29;
        s += m;
    }
    return s;
}

typedef struct {
    CUdeviceptr base;
    size_t size;
    u64 *h0;
} SxAlloc;

typedef struct {
    CUdeviceptr p;
    size_t n, off; /* bytes, and where in the host copies */
} SxRange;

typedef struct {
    const char *kname;
    unsigned grid[3], block[3], shared;
    CUhandle stream;
    void **args;
    SxRange *rg;
    int nrg;
    size_t bytes;
    unsigned char *s1, *ref, *buf, *mask;
    unsigned char *dref; /* the driver's answer from the start (s1 itself where the start is zero) */
    int zero, calls, reps;
    int nondet; /* runs of the same code disagree somewhere (atomics): every word is compared as a float, within 1e-3 */
    CUhandle ev0, ev1;
    unsigned char *ownimg; /* the first cubin timed: our own baseline */
    size_t ownlen;
    double town;
    int verbose;
} SxCtx;

static int sx_hash(CUdeviceptr base, size_t size, u64 *out)
{
    static CUhandle mod, fn;
    CUdeviceptr d = 0;
    u64 nw = size / 4;
    size_t nc = (size + SX_CHUNK - 1) / SX_CHUNK;
    void *a[3];
    int r = 0;
    if (!fn && (r = hw.ModuleLoadData(&mod, sx_hash_ptx)) == 0)
        r = hw.ModuleGetFunction(&fn, mod, "sxh");
    if (!r)
        r = hw.MemAlloc(&d, nc * 8);
    if (!r)
        r = hw.MemsetD8(d, 0, nc * 8);
    a[0] = &base, a[1] = &nw, a[2] = &d;
    if (!r)
        r = hw.LaunchKernel(fn, (unsigned)nc, 1, 1, 256, 1, 1, 0, 0, a, 0);
    if (!r)
        r = hw.CtxSynchronize();
    if (!r)
        r = hw.MemcpyDtoH(out, d, nc * 8);
    if (d)
        hw.MemFree(d);
    return r;
}

/* the written chunks as a run starts from them: zero where they were all zero before the program's launch, else
   as that launch left them (the kernel then adds to or reads them again: every run, the baseline's too, starts from
   the same bytes) */
static int sx_restore(SxCtx *c)
{
    int i, r = 0;
    for (i = 0; i < c->nrg && !r; i++)
        r = c->zero ? hw.MemsetD8(c->rg[i].p, 0, c->rg[i].n) : hw.MemcpyHtoD(c->rg[i].p, c->s1 + c->rg[i].off, c->rg[i].n);
    return r;
}

static int sx_read(SxCtx *c, unsigned char *to)
{
    int i, r = 0;
    for (i = 0; i < c->nrg && !r; i++)
        r = hw.MemcpyDtoH(to + c->rg[i].off, c->rg[i].p, c->rg[i].n);
    return r;
}

static int sx_launch(SxCtx *c, CUhandle fh)
{
    if (c->shared > 48 * 1024)
        hw.FuncSetAttribute(fh, 8, (int)c->shared);
    return hw.LaunchKernel(fh, c->grid[0], c->grid[1], c->grid[2], c->block[0], c->block[1], c->block[2], c->shared, c->stream, c->args, 0);
}

/* the least of reps launches, s */
static int sx_time(SxCtx *c, CUhandle fh, double *t)
{
    int i, r = 0;
    *t = 1e30;
    for (i = 0; i < c->reps && !r; i++) {
        float ms = 0;
        if (c->zero && (r = sx_restore(c))) /* (a sum from zero each time; otherwise as the last run left them) */
            break;
        r = hw.EventRecordWithFlags(c->ev0, c->stream, 0);
        if (!r)
            r = sx_launch(c, fh);
        if (!r)
            r = hw.EventRecordWithFlags(c->ev1, c->stream, 0);
        if (!r)
            r = hw.EventSynchronize(c->ev1);
        if (!r)
            r = hw.EventElapsedTime(&ms, c->ev0, c->ev1);
        if (!r && ms * 1e-3 < *t)
            *t = ms * 1e-3;
    }
    return r;
}

/* words of a and b that differ beyond the mask's tolerance */
static size_t sx_cmp(const SxCtx *c, const unsigned char *a, const unsigned char *b, int loose)
{
    size_t i, n = c->bytes / 4, bad = 0;
    const unsigned *x = (const unsigned *)a, *y = (const unsigned *)b;
    for (i = 0; i < n; i++)
        if (x[i] != y[i]) {
            float fx, fy, d, m;
            memcpy(&fx, &x[i], 4);
            memcpy(&fy, &y[i], 4);
            if (!c->mask[i] && !loose && !c->nondet) {
                bad++;
                continue;
            }
            if (fx != fx && fy != fy)
                continue;
            d = fx > fy ? fx - fy : fy - fx;
            m = (fx < 0 ? -fx : fx) > (fy < 0 ? -fy : fy) ? (fx < 0 ? -fx : fx) : (fy < 0 ? -fy : fy);
            if (!(d <= (c->mask[i] ? 0.02f : 1e-3f) * m))
                bad++;
        }
    return bad;
}

/* px_super's timer: load, run once against the reference, time */
static int sx_timer(void *ctx, const unsigned char *img, size_t len, double *us)
{
    SxCtx *c = (SxCtx *)ctx;
    CUhandle mod = 0, fh = 0;
    int r, first = c->calls++ == 0;
    size_t bad;
    r = hw.ModuleLoadData(&mod, img);
    if (r)
        return r == 700 || r == 719 ? 2 : 1;
    r = hw.ModuleGetFunction(&fh, mod, c->kname);
    if (!r)
        r = sx_restore(c);
    if (!r)
        r = sx_launch(c, fh);
    if (!r)
        r = hw.CtxSynchronize();
    if (!r)
        r = sx_read(c, c->buf);
    if (r) {
        hw.ModuleUnload(mod);
        return 2;
    }
    if (first) {
        /* our baseline: close to the driver's answer, and its own reference (with the words two runs disagree on) */
        size_t i;
        bad = sx_cmp(c, c->buf, c->dref ? c->dref : c->s1, 1);
        if (bad && c->verbose)
            fprintf(stderr, "mcuda: super: %s: our own code differs from the driver's in %lu of %lu words\n", c->kname, (unsigned long)bad,
                    (unsigned long)(c->bytes / 4));
        memcpy(c->ref, c->buf, c->bytes);
        if (!(r = sx_restore(c)) && !(r = sx_launch(c, fh)) && !(r = hw.CtxSynchronize()))
            r = sx_read(c, c->buf);
        if (r) {
            hw.ModuleUnload(mod);
            return 2;
        }
        for (i = 0; i < c->bytes / 4; i++)
            if (((unsigned *)c->buf)[i] != ((unsigned *)c->ref)[i])
                c->mask[i] = 1, c->nondet = 1;
        if (bad && sx_mode() == 1) {
            hw.ModuleUnload(mod);
            return 1;
        }
        c->ownimg = (unsigned char *)xrealloc(0, len);
        memcpy(c->ownimg, img, len);
        c->ownlen = len;
    } else if ((bad = sx_cmp(c, c->buf, c->ref, 0)) != 0) {
        if (c->verbose > 1)
            fprintf(stderr, "mcuda: super: %s: a candidate differs in %lu words\n", c->kname, (unsigned long)bad);
        hw.ModuleUnload(mod);
        return 1;
    }
    r = sx_time(c, fh, us);
    hw.ModuleUnload(mod);
    if (first && !r)
        c->town = *us;
    return r ? 2 : 0;
}

/* the decision file: "mcuda-sx STAMP\nMODE\nLABEL\n" then the cubin (MODE o or s) */
static void sx_path(char *out, const char *path)
{
    sprintf(out, "%.1080s.%s", path, sx_mode() == 2 ? "sxs" : "sx");
}

static int sx_apply(Kern *K, const unsigned char *img)
{
    CUhandle m = 0, f = 0;
    int r = hw.ModuleLoadData(&m, img);
    if (!r)
        r = hw.ModuleGetFunction(&f, m, K->sxk);
    if (r) {
        if (m)
            hw.ModuleUnload(m);
        return r;
    }
    hw.ModuleUnload(K->module);
    K->module = m;
    K->f = f;
    return 0;
}

/* kload_x's: the kernel's choice from the cache, or the texts kept for its first launch */
static void sx_prepare(Kern *K, Job *J)
{
    char p[1200], *d;
    size_t n = 0;
    int i;
    int major = 0;
    if (hw.DeviceGetAttribute(&major, 75, hw_dev) || major != 12 || !J->have_path) {
        if (getenv("MCUDA_SUPER_LOG") && atoi(getenv("MCUDA_SUPER_LOG")) > 2)
            fprintf(stderr, "mcuda: super: %s: not searched (sm %d, cache %d)\n", J->kname, major, J->have_path);
        return;
    }
    K->sxk = strdup(J->kname);
    sx_path(p, J->path);
    K->sxp = strdup(p);
    d = (char *)cache_read(p, &n);
    if (d) {
        char *a = memchr(d, '\n', n), *b = a ? memchr(a + 1, '\n', n - (size_t)(a + 1 - d)) : 0,
             *c = b ? memchr(b + 1, '\n', n - (size_t)(b + 1 - d)) : 0;
        int ok = c && !strncmp(d, "mcuda-sx ", 9) && (size_t)(a - d - 9) == strlen(hw_sass_stamp) && !strncmp(d + 9, hw_sass_stamp, strlen(hw_sass_stamp));
        if (ok) {
            K->sx = 2;
            if (a[1] != 'd' && sx_apply(K, (const unsigned char *)c + 1) && verbose())
                fprintf(stderr, "mcuda: super: %s: the driver does not load the code kept for it\n", K->sxk);
            if (verbose())
                fprintf(stderr, "mcuda: super: %s: %.*s (kept)\n", K->sxk, (int)(c - b - 1), b + 1);
            free(d);
            return;
        }
        free(d);
    }
    /* (a search that never ended: the program died in it) */
    strcat(p, "run");
    if (cache_read(p, &n)) {
        K->sx = 2;
        if (verbose())
            fprintf(stderr, "mcuda: super: %s: a run died searching it: the driver's code\n", K->sxk);
        return;
    }
    K->sxt = (char **)xrealloc(0, (size_t)(J->ntext + 1) * sizeof *K->sxt);
    for (i = 0; i < J->ntext; i++)
        if (J->texts[i].p)
            K->sxt[K->sxn++] = strdup(J->texts[i].p);
    K->sx = 1;
}

static void sx_decide(Kern *K, int mode, const char *label, const unsigned char *img, size_t len)
{
    size_t hl = strlen(hw_sass_stamp) + strlen(label) + 32;
    char *b = (char *)xrealloc(0, hl + len), run[1200];
    int n = sprintf(b, "mcuda-sx %s\n%c\n%s\n", hw_sass_stamp, mode, label);
    if (len)
        memcpy(b + n, img, len);
    cache_write(K->sxp, b, (size_t)n + len);
    free(b);
    sprintf(run, "%.1100srun", K->sxp);
    remove(run);
    if (mode != 'd' && sx_apply(K, img) && verbose())
        fprintf(stderr, "mcuda: super: %s: the driver does not load the chosen code\n", K->sxk);
    K->sx = 2;
}

/* The first launch of a kernel to search: the program's launch is run here (*launched), with the driver's code. */
static int sx_search(Kern *K, const unsigned grid[3], const unsigned block[3], unsigned shared, CUhandle stream, void **args,
                     int *launched)
{
    SxCtx c;
    SxAlloc al[64];
    int nal = 0, i, j, k, r = 0, np = 0, cap = 0;
    size_t pofs[256];
    char run[1200], why[256];
    double t0, tdrv = 1e30, minus = sx_envf("MCUDA_SUPER_MIN", 50) * 1e-6;
    const char *only = getenv("MCUDA_SUPER_ONLY");
    struct px_super_opt o;
    struct px_super_res res;
    *launched = 0;
    memset(&c, 0, sizeof c);
    c.verbose = getenv("MCUDA_SUPER_LOG") ? atoi(getenv("MCUDA_SUPER_LOG")) : verbose();
    if (only && !strstr(K->sxk, only)) {
        K->sx = 2;
        return 0;
    }
    if (stream) {
        int cs = 0;
        if (!hw.StreamIsCapturing(stream, &cs) && cs)
            return 0; /* (later: a launch outside the capture) */
    }
    {
        /* the parameters' sizes, from the entry's text */
        const char *t = 0, *e;
        char pat[320];
        sprintf(pat, ".entry %.300s(", K->sxk);
        for (i = 0; i < K->sxn && !t; i++)
            t = strstr(K->sxt[i], pat);
        if (!t) {
            K->sx = 2;
            return 0;
        }
        e = strchr(t, ')');
        for (t = strchr(t, '('); t && e && t < e && np < 256; np++) {
            const char *q = strstr(t, ".param"), *z;
            long sz = 8, cnt = 1;
            if (!q || q > e)
                break;
            z = q + 6;
            while (*z && *z != ',' && *z != ')') {
                if (!strncmp(z, ".u8", 3) || !strncmp(z, ".s8", 3) || !strncmp(z, ".b8", 3))
                    sz = 1;
                else if (!strncmp(z, ".u16", 4) || !strncmp(z, ".s16", 4) || !strncmp(z, ".b16", 4) || !strncmp(z, ".f16", 4))
                    sz = 2;
                else if (!strncmp(z, ".u32", 4) || !strncmp(z, ".s32", 4) || !strncmp(z, ".b32", 4) || !strncmp(z, ".f32", 4))
                    sz = 4;
                else if (*z == '[')
                    cnt = atol(z + 1);
                z++;
            }
            pofs[np] = (size_t)(sz * cnt);
            t = z;
        }
    }
    /* the allocations the arguments point into */
    for (i = 0; i < np; i++)
        for (j = 0; j + 8 <= (int)pofs[i]; j += 8) {
            CUdeviceptr v, b = 0;
            size_t sz = 0;
            memcpy(&v, (const char *)args[i] + j, 8);
            if (!v || hw.MemGetAddressRange(&b, &sz, v) || !sz)
                continue;
            for (k = 0; k < nal && al[k].base != b; k++)
                ;
            if (k == nal && nal < 64) {
                al[nal].base = b;
                al[nal].size = sz;
                al[nal++].h0 = 0;
            }
        }
    if (!nal) {
        K->sx = 2;
        return 0;
    }
    sprintf(run, "%.1100srun", K->sxp);
    cache_write(run, "searching\n", 10);
    r = hw.CtxSynchronize();
    for (k = 0; k < nal && !r; k++) {
        al[k].h0 = (u64 *)xrealloc(0, ((al[k].size + SX_CHUNK - 1) / SX_CHUNK) * 8);
        r = sx_hash(al[k].base, al[k].size, al[k].h0);
    }
    if (r)
        goto out;
    /* the program's launch */
    c.kname = K->sxk;
    memcpy(c.grid, grid, sizeof c.grid);
    memcpy(c.block, block, sizeof c.block);
    c.shared = shared;
    c.stream = stream;
    c.args = args;
    c.reps = (int)sx_envf("MCUDA_SUPER_REPS", 10);
    hw.EventCreate(&c.ev0, 0);
    hw.EventCreate(&c.ev1, 0);
    t0 = now();
    r = sx_launch(&c, K->f);
    *launched = 1;
    if (!r)
        r = hw.CtxSynchronize();
    tdrv = now() - t0;
    if (r)
        goto out;
    if (sx_mode() == 1 && tdrv < minus) {
        remove(run);
        sx_decide(K, 'd', "the driver's (short)", 0, 0);
        goto out;
    }
    /* what it wrote */
    for (k = 0; k < nal && !r; k++) {
        size_t nc = (al[k].size + SX_CHUNK - 1) / SX_CHUNK, a;
        u64 *h1 = (u64 *)xrealloc(0, nc * 8);
        r = sx_hash(al[k].base, al[k].size, h1);
        for (a = 0; !r && a < nc; a++)
            if (h1[a] != al[k].h0[a]) {
                size_t lo = a * SX_CHUNK, hi = lo + SX_CHUNK > al[k].size ? al[k].size : lo + SX_CHUNK;
                if (al[k].h0[a] != sx_zhash((hi - lo) / 4))
                    c.zero = -1;
                hi &= ~(size_t)3;
                if (c.nrg && c.rg[c.nrg - 1].p + c.rg[c.nrg - 1].n == al[k].base + lo)
                    c.rg[c.nrg - 1].n += hi - lo;
                else {
                    if (c.nrg == cap)
                        c.rg = (SxRange *)xrealloc(c.rg, (size_t)(cap = cap ? 2 * cap : 16) * sizeof *c.rg);
                    c.rg[c.nrg].p = al[k].base + lo;
                    c.rg[c.nrg].n = hi - lo;
                    c.nrg++;
                }
            }
        free(h1);
    }
    for (i = 0; i < c.nrg; i++)
        c.rg[i].off = c.bytes, c.bytes += c.rg[i].n;
    if (r || !c.bytes) {
        if (!r) {
            remove(run);
            sx_decide(K, 'd', "the driver's (writes nothing to check)", 0, 0);
        }
        goto out;
    }
    c.zero = c.zero == 0;
    c.s1 = (unsigned char *)xrealloc(0, c.bytes);
    c.ref = (unsigned char *)xrealloc(0, c.bytes);
    c.buf = (unsigned char *)xrealloc(0, c.bytes);
    c.mask = (unsigned char *)calloc(c.bytes / 4 + 1, 1);
    if ((r = sx_read(&c, c.s1)))
        goto out;
    /* the driver's code again: idempotent (or zero-started) and how deterministic */
    if (!(r = sx_restore(&c)) && !(r = sx_launch(&c, K->f)) && !(r = hw.CtxSynchronize()))
        r = sx_read(&c, c.buf);
    if (r)
        goto out;
    {
        size_t w, nd = 0;
        for (w = 0; w < c.bytes / 4; w++)
            if (((unsigned *)c.buf)[w] != ((unsigned *)c.s1)[w])
                c.mask[w] = 1, nd++;
        if (nd && !c.zero) {
            /* (it reads what it writes: the runs start from what the program's launch left, and the driver's code
               from there is what disagrees between runs of it) */
            memset(c.mask, 0, c.bytes / 4 + 1);
            if (!(r = sx_restore(&c)) && !(r = sx_launch(&c, K->f)) && !(r = hw.CtxSynchronize()))
                r = sx_read(&c, c.ref);
            if (!r && !(r = sx_restore(&c)) && !(r = sx_launch(&c, K->f)) && !(r = hw.CtxSynchronize()))
                r = sx_read(&c, c.buf);
            if (r)
                goto out;
            for (nd = w = 0; w < c.bytes / 4; w++)
                if (((unsigned *)c.buf)[w] != ((unsigned *)c.ref)[w])
                    c.mask[w] = 1, nd++;
            /* (the driver's answer to compare our baseline with: from the same start) */
            {
                unsigned char *t = c.s1;
                c.s1 = c.ref;
                c.ref = t;
                c.dref = c.s1; /* (the driver's from S1) */
                c.s1 = c.ref;  /* (the start: the program's state) */
                c.ref = (unsigned char *)xrealloc(0, c.bytes);
            }
        }
    }
    for (i = 0; i < (int)(c.bytes / 4) && !c.nondet; i++)
        c.nondet = c.mask[i];
    if ((r = sx_time(&c, K->f, &tdrv)))
        goto out;
    if (c.verbose)
        fprintf(stderr, "mcuda: super: %s: %lu bytes written in %d ranges (%s), the driver's code %.1f us\n", K->sxk, (unsigned long)c.bytes, c.nrg,
                c.zero ? "from zero" : c.dref ? "from the program's state" : "idempotent", tdrv * 1e6);
    memset(&o, 0, sizeof o);
    o.secs = sx_envf("MCUDA_SUPER_SECS", 4);
    o.chains = (int)sx_envf("MCUDA_SUPER_CHAINS", 3);
    o.knobs = (int)sx_envf("MCUDA_SUPER_KNOBS", 1);
    o.ctl = (int)sx_envf("MCUDA_SUPER_CTL", 1);
    o.seed = 1;
    o.verbose = c.verbose > 1;
    why[0] = 0;
    jit_enter();
    {
        int maj = 0, mn = 0;
        hw.DeviceGetAttribute(&maj, 75, hw_dev);
        hw.DeviceGetAttribute(&mn, 76, hw_dev);
        sass_set_sm(maj * 10 + mn);
    }
    k = px_super((const char *const *)K->sxt, K->sxn, K->sxk, &o, sx_timer, &c, &res, why);
    jit_leave();
    if (k == 2) {
        r = 719;
        goto out;
    }
    {
        double t2 = 1e30;
        if (!sx_time(&c, K->f, &t2) && t2 < tdrv)
            tdrv = t2;
    }
    /* back to the program's state */
    r = sx_restore(&c);
    for (i = 0; i < c.nrg && !r; i++)
        r = hw.MemcpyHtoD(c.rg[i].p, c.s1 + c.rg[i].off, c.rg[i].n);
    if (!r)
        r = hw.CtxSynchronize();
    if (r)
        goto out;
    {
        char lab[400];
        int pick = k < 0 || !c.ownimg ? 'd' : res.img && (sx_mode() == 2 || res.best_us < tdrv * 0.98) ? 's' : (sx_mode() == 2 || res.base_us < tdrv * 0.98) ? 'o' : 'd';
        snprintf(lab, sizeof lab, "%s: driver %.1f us, own %.1f us, super %.1f us (%s; %d tried, %d wrong)",
                 pick == 'd' ? "the driver's" : pick == 'o' ? "own" : "super", tdrv * 1e6, res.base_us * 1e6, res.best_us * 1e6, res.label, res.tried,
                 res.wrong);
        if (k < 0)
            snprintf(lab, sizeof lab, "the driver's (no code of our own: %.200s)", why);
        if (c.verbose || getenv("MCUDA_SUPER_REPORT"))
            fprintf(stderr, "mcuda: super: %s: %s\n", K->sxk, lab);
        sx_decide(K, pick, lab, pick == 's' ? res.img : pick == 'o' ? c.ownimg : 0, pick == 's' ? res.len : pick == 'o' ? c.ownlen : 0);
    }
    free(res.img);
out:
    for (k = 0; k < nal; k++)
        free(al[k].h0);
    free(c.rg);
    free(c.s1);
    free(c.ref);
    free(c.buf);
    free(c.mask);
    free(c.dref);
    free(c.ownimg);
    if (c.ev0)
        hw.EventDestroy(c.ev0);
    if (c.ev1)
        hw.EventDestroy(c.ev1);
    if (K->sx == 3)
        K->sx = 2;
    if (r && c.verbose)
        fprintf(stderr, "mcuda: super: %s: error %d\n", K->sxk, r);
    return r;
}

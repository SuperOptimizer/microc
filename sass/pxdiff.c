/* pxdiff: run one kernel from two cubins (our own SASS, ptxas's) on the same inputs and compare what they write.

   usage: pxdiff CASE.txt OWN.cubin REF.cubin [DIR]

   CASE.txt (the case format of pxreduce.c): entry NAME, grid x y z, block x y z, smem N, seed N, model exact|ulp,
   buf i bytes seed|zero|file:<name> (file names relative to DIR), scalar i type value (type u32 s32 u64 s64 f32 f64),
   out i (a buffer compared; several allowed). Parameter i is the kernel's i-th: a buffer's device address (.u64) or the
   scalar. Every buffer is made afresh for each side from the seed, so the two see the same bytes.
   Exit 0: every out buffer the same (model exact: word for word, but two words that are both f32 NaNs agree, since PTX
   leaves a NaN's payload unspecified (ptxas passes an input's on through neg / abs / min, our SASS may give the
   canonical 7fffffff); ulp: as 4-byte floats within 2 ulps, NaN = NaN);
   1: they differ, with one line `out <i> idx <n> own <hex> ref <hex> <model>` (n the first differing 4-byte word; a
   side that faults: idx -1, its CUDA error as own / ref); 2: the case or a cubin cannot be run (both sides fault, a
   cubin the driver refuses, no GPU). No GPU library is linked: libcuda.so.1 is opened at run time. */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned long u64; /* (64 bits: x86-64 Linux) */
#define MAXP 64

static void *L;
typedef void (*fnp)(void);
static fnp sym(const char *n)
{
    void *p = dlsym(L, n);
    fnp f;
    if (!p) {
        fprintf(stderr, "pxdiff: libcuda has no %s\n", n);
        exit(2);
    }
    memcpy(&f, &p, sizeof f); /* (a function's address as dlsym gives it) */
    return f;
}

static int (*cuInit)(unsigned);
static int (*cuDeviceGet)(int *, int);
static int (*cuCtxRetain)(void **, int);
static int (*cuCtxSet)(void *);
static int (*cuCtxSync)(void);
static int (*cuModLoad)(void **, const void *);
static int (*cuModUnload)(void *);
static int (*cuGetFn)(void **, void *, const char *);
static int (*cuAlloc)(u64 *, size_t);
static int (*cuFree)(u64);
static int (*cuHtoD)(u64, const void *, size_t);
static int (*cuDtoH)(void *, u64, size_t);
static int (*cuAttr)(void *, int, int);
static int (*cuLaunch)(void *, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, void *, void **,
                       void **);

/* the case */
static char entry[256], model[16] = "exact", dir[1024] = ".";
static unsigned grid[3] = {1, 1, 1}, block[3] = {1, 1, 1}, smem;
static u64 seed = 1;
static int np, kind[MAXP], isout[MAXP]; /* kind: 0 none, 1 buffer, 2 scalar */
static size_t bytes[MAXP];
static char init[MAXP][300];
static unsigned char sval[MAXP][8];
static int ssize[MAXP];

static void *slurp(const char *p, size_t *n)
{
    FILE *f = fopen(p, "rb");
    void *b;
    long sz;
    if (!f)
        return 0;
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc((size_t)sz + 1);
    if (!b || fread(b, 1, (size_t)sz, f) != (size_t)sz) {
        fclose(f);
        free(b);
        return 0;
    }
    fclose(f);
    *n = (size_t)sz;
    return b;
}

static int read_case(const char *path)
{
    FILE *f = fopen(path, "r");
    char l[1024];
    if (!f)
        return 0;
    while (fgets(l, sizeof l, f)) {
        int i;
        char w[32], t[16], v[300];
        if (sscanf(l, "entry %255s", entry) == 1 || sscanf(l, "model %15s", model) == 1)
            continue;
        if (sscanf(l, "grid %u %u %u", &grid[0], &grid[1], &grid[2]) == 3 ||
            sscanf(l, "block %u %u %u", &block[0], &block[1], &block[2]) == 3 || sscanf(l, "smem %u", &smem) == 1 ||
            sscanf(l, "seed %lu", &seed) == 1)
            continue;
        if (sscanf(l, "%31s %d", w, &i) == 2 && (i < 0 || i >= MAXP))
            return 0;
        if (sscanf(l, "buf %d %31s %299s", &i, w, v) == 3) {
            kind[i] = 1;
            bytes[i] = (size_t)strtoul(w, 0, 10);
            strcpy(init[i], v);
        } else if (sscanf(l, "scalar %d %15s %299s", &i, t, v) == 3) {
            kind[i] = 2;
            memset(sval[i], 0, 8);
            if (!strcmp(t, "f32")) {
                float x = (float)strtod(v, 0);
                memcpy(sval[i], &x, 4), ssize[i] = 4;
            } else if (!strcmp(t, "f64")) {
                double x = strtod(v, 0);
                memcpy(sval[i], &x, 8), ssize[i] = 8;
            } else if (t[1] == '6') {
                u64 x = (u64)strtol(v, 0, 0);
                memcpy(sval[i], &x, 8), ssize[i] = 8;
            } else {
                unsigned x = (unsigned)strtol(v, 0, 0);
                memcpy(sval[i], &x, 4), ssize[i] = 4;
            }
        } else if (sscanf(l, "out %d", &i) == 1)
            isout[i] = 1;
        else
            continue;
        if (i + 1 > np)
            np = i + 1;
    }
    fclose(f);
    return entry[0] != 0;
}

/* buffer i's bytes: seeded (xorshift64*, the seed and i), zero, or a file's */
static unsigned char *fill(int i)
{
    unsigned char *b = (unsigned char *)calloc(bytes[i] ? bytes[i] : 1, 1);
    size_t k;
    if (!b)
        return 0;
    if (!strcmp(init[i], "seed")) {
        u64 x = seed * 0x9e3779b97f4a7c15UL + (u64)i * 0xbf58476d1ce4e5b9UL + 1;
        for (k = 0; k < bytes[i]; k += 8) {
            u64 r;
            size_t m;
            x ^= x >> 12, x ^= x << 25, x ^= x >> 27;
            r = x * 0x2545f4914f6cdd1dUL;
            m = bytes[i] - k < 8 ? bytes[i] - k : 8;
            memcpy(b + k, &r, m);
        }
    } else if (!strncmp(init[i], "file:", 5)) {
        char p[1400];
        size_t n = 0;
        unsigned char *d;
        sprintf(p, "%s/%s", dir, init[i] + 5);
        if (!(d = (unsigned char *)slurp(p, &n))) {
            free(b);
            return 0;
        }
        memcpy(b, d, n < bytes[i] ? n : bytes[i]);
        free(d);
    }
    return b;
}

/* one side: load, launch, read the out buffers back into res[i]; 0, or the CUDA error (negative: the case's fault) */
static int run(const char *cubin, unsigned char **res)
{
    size_t n;
    void *img = slurp(cubin, &n), *mod = 0, *fn = 0, *args[MAXP];
    u64 dp[MAXP];
    int i, r;
    memset(dp, 0, sizeof dp);
    if (!img)
        return -1;
    if ((r = cuModLoad(&mod, img)) != 0 || (r = cuGetFn(&fn, mod, entry)) != 0) {
        free(img);
        return r ? r : -1;
    }
    free(img);
    if (smem > 48 * 1024)
        cuAttr(fn, 8, (int)smem);
    for (i = 0; i < np; i++) {
        if (kind[i] == 1) {
            unsigned char *b = fill(i);
            if (!b || cuAlloc(&dp[i], bytes[i] ? bytes[i] : 1) || cuHtoD(dp[i], b, bytes[i]))
                return -1;
            free(b);
            args[i] = &dp[i];
        } else if (kind[i] == 2)
            args[i] = sval[i];
        else
            return -1;
    }
    r = cuLaunch(fn, grid[0], grid[1], grid[2], block[0], block[1], block[2], smem, 0, args, 0);
    if (!r)
        r = cuCtxSync();
    for (i = 0; i < np && !r; i++)
        if (isout[i]) {
            res[i] = (unsigned char *)malloc(bytes[i] ? bytes[i] : 1);
            if (!res[i] || cuDtoH(res[i], dp[i], bytes[i]))
                r = -1;
        }
    for (i = 0; i < np; i++)
        if (dp[i])
            cuFree(dp[i]);
    cuModUnload(mod);
    return r;
}

static long ordered(unsigned u) { return (u & 0x80000000u) ? -(long)(u & 0x7fffffffu) : (long)u; }

int main(int argc, char **argv)
{
    unsigned char *own[MAXP], *ref[MAXP];
    void *ctx;
    int dev, i, ro, rr, ulp;
    if (argc < 4) {
        fprintf(stderr, "usage: pxdiff CASE.txt OWN.cubin REF.cubin [DIR]\n");
        return 2;
    }
    if (argc > 4)
        strncpy(dir, argv[4], sizeof dir - 1);
    if (!read_case(argv[1])) {
        fprintf(stderr, "pxdiff: %s: not a case\n", argv[1]);
        return 2;
    }
    ulp = !strcmp(model, "ulp");
    if (!(L = dlopen("libcuda.so.1", RTLD_NOW))) {
        fprintf(stderr, "pxdiff: no libcuda.so.1\n");
        return 2;
    }
    cuInit = (int (*)(unsigned))sym("cuInit");
    cuDeviceGet = (int (*)(int *, int))sym("cuDeviceGet");
    cuCtxRetain = (int (*)(void **, int))sym("cuDevicePrimaryCtxRetain");
    cuCtxSet = (int (*)(void *))sym("cuCtxSetCurrent");
    cuCtxSync = (int (*)(void))sym("cuCtxSynchronize");
    cuModLoad = (int (*)(void **, const void *))sym("cuModuleLoadData");
    cuModUnload = (int (*)(void *))sym("cuModuleUnload");
    cuGetFn = (int (*)(void **, void *, const char *))sym("cuModuleGetFunction");
    cuAlloc = (int (*)(u64 *, size_t))sym("cuMemAlloc_v2");
    cuFree = (int (*)(u64))sym("cuMemFree_v2");
    cuHtoD = (int (*)(u64, const void *, size_t))sym("cuMemcpyHtoD_v2");
    cuDtoH = (int (*)(void *, u64, size_t))sym("cuMemcpyDtoH_v2");
    cuAttr = (int (*)(void *, int, int))sym("cuFuncSetAttribute");
    cuLaunch = (int (*)(void *, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, void *, void **,
                        void **))sym("cuLaunchKernel");
    if (cuInit(0) || cuDeviceGet(&dev, 0) || cuCtxRetain(&ctx, dev) || cuCtxSet(ctx)) {
        fprintf(stderr, "pxdiff: no device\n");
        return 2;
    }
    memset(own, 0, sizeof own);
    memset(ref, 0, sizeof ref);
    /* (a fault ends the context: the reference runs first, in a fresh one each if the first faults) */
    rr = run(argv[3], ref);
    if (rr > 0) { /* a sticky error: a new process would be needed for the other side; report it as such */
        fprintf(stderr, "pxdiff: the reference faults (%d)\n", rr);
        return 2;
    }
    ro = run(argv[2], own);
    if (rr < 0 || ro < 0) {
        fprintf(stderr, "pxdiff: the case cannot be run (%d %d)\n", rr, ro);
        return 2;
    }
    if (ro) {
        for (i = 0; i < np && !isout[i]; i++)
            ;
        printf("out %d idx -1 own err%d ref 0 %s\n", i, ro, model);
        return 1;
    }
    for (i = 0; i < np; i++) {
        size_t k, nw;
        if (!isout[i])
            continue;
        nw = bytes[i] / 4;
        for (k = 0; k < nw; k++) {
            unsigned a, b;
            memcpy(&a, own[i] + 4 * k, 4);
            memcpy(&b, ref[i] + 4 * k, 4);
            if (a == b)
                continue;
            {
                int na = (a & 0x7f800000u) == 0x7f800000u && (a & 0x7fffffu), nb = (b & 0x7f800000u) == 0x7f800000u && (b & 0x7fffffu);
                long d = ordered(a) - ordered(b);
                if ((na && nb) || (ulp && !na && !nb && d >= -2 && d <= 2))
                    continue;
            }
            printf("out %d idx %lu own %08x ref %08x %s\n", i, (unsigned long)k, a, b, model);
            return 1;
        }
        if (memcmp(own[i] + 4 * nw, ref[i] + 4 * nw, bytes[i] - 4 * nw)) {
            printf("out %d idx %lu own tail ref tail %s\n", i, (unsigned long)nw, model);
            return 1;
        }
    }
    return 0;
}

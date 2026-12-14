/* amdtool.c - the AMD back end's own tool (for testing; not part of the run time):
     amdtool enc FILE          each line "FORMAT instruction" (gcn_ops.txt): parsed, encoded, and printed back
                               with its bytes as "text ; [0x..,0x..]" (cuda/tests/amd/enccheck.sh compares with an assembler)
     amdtool run-vadd [ASM]    the spike: a vector add written in assembler (cuda/amd/t/vadd.s), dispatched on the first
                               GPU through the KFD (kfd.c), its result checked
     amdtool info              the GPUs the KFD shows */
#include "gcn.h"
#include "kfd.h"
#include "pg.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


struct labs {
    char name[64][32];
    int n;
};

static int label_of(void *ctx, const char *name)
{
    struct labs *L = (struct labs *)ctx;
    int i;
    char nm[32];
    snprintf(nm, sizeof nm, "%s", name);
    for (i = 0; nm[i]; i++)
        if (nm[i] == ':' || nm[i] == ' ' || nm[i] == '\n')
            nm[i] = 0;
    for (i = 0; i < L->n; i++)
        if (!strcmp(L->name[i], nm))
            return i;
    snprintf(L->name[L->n], 32, "%s", nm);
    return L->n++;
}

/* assembler text into instructions (labels: "NAME:" lines) */
static int parse_text(const struct gcn_target *t, const char *text, struct gmi *mi, int max)
{
    struct labs L;
    char line[512];
    const char *p = text, *e, *err;
    int n = 0;
    L.n = 0;
    while (*p) {
        size_t k;
        char *q;
        e = strchr(p, '\n');
        if (!e)
            e = p + strlen(p);
        k = (size_t)(e - p) < sizeof line - 1 ? (size_t)(e - p) : sizeof line - 1;
        memcpy(line, p, k);
        line[k] = 0;
        p = *e ? e + 1 : e;
        for (q = line; *q == ' ' || *q == '\t'; q++)
            ;
        if (!*q || *q == '#' || *q == '/' || *q == ';' || *q == '.')
            continue;
        if (q[strlen(q) - 1] == ':') {
            memset(&mi[n], 0, sizeof mi[n]);
            mi[n].op = G_LABEL;
            mi[n++].imm = label_of(&L, q);
            continue;
        }
        if (n >= max || gcn_parse(t, q, &mi[n], label_of, &L, &err)) {
            fprintf(stderr, "amdtool: %s: %s\n", q, n >= max ? "too long" : err);
            return -1;
        }
        n++;
    }
    return n;
}

static char *slurp(const char *fn)
{
    FILE *f = fopen(fn, "rb");
    long n;
    char *b;
    if (!f)
        return 0;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = (char *)malloc((size_t)n + 1);
    n = (long)fread(b, 1, (size_t)n, f);
    b[n] = 0;
    fclose(f);
    return b;
}

static int cmd_enc(const char *fn, const char *tg)
{
    struct gcn_target t;
    char line[512], txt[600];
    FILE *f = fopen(fn, "r");
    struct gmi m;
    unsigned w[8];
    const char *err;
    int bad = 0;
    gcn_target_of(tg ? (unsigned)atoi(tg) : 100300, &t);
    if (!f)
        return 1;
    while (fgets(line, sizeof line, f)) {
        char *p = line, *q;
        int k, i;
        line[strcspn(line, "\n")] = 0;
        if (!*p || *p == '#')
            continue;
        q = strchr(p, ' ');
        if (!q)
            continue;
        q++;
        if (gcn_parse(&t, q, &m, label_of, &(struct labs){{{0}}, 0}, &err)) {
            printf("# %s: %s\n", q, err);
            bad++;
            continue;
        }
        if (m.lit == 1 && gcn_ops[m.op].fmt == GF_SOPP)
            m.lit = 0, m.imm = 1;
        k = gcn_encode(&t, &m, w);
        gcn_print(&t, &m, txt, sizeof txt);
        if (k <= 0) {
            printf("# %s: not encoded\n", q);
            bad++;
            continue;
        }
        printf("%s ; [", q);
        for (i = 0; i < k * 4; i++)
            printf("%s0x%02x", i ? "," : "", w[i / 4] >> (8 * (i % 4)) & 255);
        printf("] ; %s\n", txt);
    }
    fclose(f);
    return bad != 0;
}

/* a kernel descriptor (amdhsa: 64 bytes) for wave32 RDNA */
struct kd {
    unsigned group_segment_fixed_size, private_segment_fixed_size, kernarg_size, reserved0;
    long long kernel_code_entry_byte_offset;
    unsigned char reserved1[20];
    unsigned rsrc3, rsrc1, rsrc2;
    unsigned short kernel_code_properties, kernarg_preload;
    unsigned reserved3;
};

static int cmd_run_vadd(const char *fn)
{
    struct amd_dev *devs;
    int nd, n, size, i, N = 1000, bad = 0;
    const char *why;
    struct gcn_target t;
    struct gmi mi[256];
    unsigned char *code, *mem;
    char *text = slurp(fn ? fn : "cuda/amd/t/vadd.s");
    float *a, *b, *c;
    struct kd *K;
    struct amd_dispatch D;
    long long id;
    char *ka;
    if (!text) {
        fprintf(stderr, "amdtool: no %s\n", fn ? fn : "cuda/amd/t/vadd.s");
        return 1;
    }
    if (!amd_open(&devs, &nd, &why)) {
        fprintf(stderr, "amdtool: no GPU: %s\n", why);
        return 1;
    }
    if (!gcn_target_of(devs[0].gfxv, &t)) {
        fprintf(stderr, "amdtool: %s is not a target\n", devs[0].name);
        return 1;
    }
    n = parse_text(&t, text, mi, 256);
    if (n < 0 || gcn_assemble(&t, mi, n, &code, &size)) {
        fprintf(stderr, "amdtool: cannot assemble\n");
        return 1;
    }
    mem = (unsigned char *)amd_alloc(&devs[0], 4096 + (size_t)size, AMD_MEM_CODE);
    if (!mem) {
        fprintf(stderr, "amdtool: no code memory\n");
        return 1;
    }
    K = (struct kd *)mem;
    memset(K, 0, sizeof *K);
    memcpy(mem + 256, code, (size_t)size);
    K->kernarg_size = 32;
    K->kernel_code_entry_byte_offset = 256;
    K->rsrc1 = (unsigned)((8 + 7) / 8 - 1) /* vgprs */ | 3u << 16 | 3u << 18 | 1u << 21 | 1u << 23 | 1u << 30;
    K->rsrc2 = 2u << 1 /* user sgprs: kernarg */ | 1u << 7 /* workgroup id x */;
    K->kernel_code_properties = 1u << 3 | 1u << 10; /* kernarg ptr, wave32 */
    a = (float *)amd_alloc(&devs[0], (size_t)N * 4, AMD_MEM_DEVICE);
    b = (float *)amd_alloc(&devs[0], (size_t)N * 4, AMD_MEM_DEVICE);
    c = (float *)amd_alloc(&devs[0], (size_t)N * 4, AMD_MEM_DEVICE);
    ka = (char *)amd_alloc(&devs[0], 4096, AMD_MEM_HOST);
    if (!a || !b || !c || !ka) {
        fprintf(stderr, "amdtool: no memory\n");
        return 1;
    }
    for (i = 0; i < N; i++)
        a[i] = (float)i, b[i] = 0.5f * (float)i, c[i] = -1;
    memcpy(ka, &a, 8);
    memcpy(ka + 8, &b, 8);
    memcpy(ka + 16, &c, 8);
    memcpy(ka + 24, &N, 4);
    memset(&D, 0, sizeof D);
    D.kd = K;
    D.kernarg = ka;
    D.grid[0] = (unsigned)(N + 63) / 64, D.grid[1] = D.grid[2] = 1;
    D.block[0] = 64, D.block[1] = D.block[2] = 1;
    printf("%s (%u CUs, wave%u, %s), %d bytes of code\n", devs[0].name, devs[0].cu_count, devs[0].wave_size,
           devs[0].local_mem ? "dGPU" : "APU", size);
    id = amd_submit(&devs[0], &D);
    if (id < 0) {
        amd_open(&devs, &nd, &why);
        fprintf(stderr, "amdtool: cannot submit: %s\n", why);
        return 1;
    }
    if (amd_wait(&devs[0], id)) {
        fprintf(stderr, "amdtool: the queue failed\n");
        return 1;
    }
    for (i = 0; i < N; i++)
        if (c[i] != 1.5f * (float)i) {
            if (bad++ < 5)
                fprintf(stderr, "c[%d] = %g, not %g\n", i, (double)c[i], 1.5 * i);
        }
    printf("vadd: %s (%d wrong)\n", bad ? "FAIL" : "ok", bad);
    return bad != 0;
}

int amd_sdma_test(struct amd_dev *d, void *dst, const void *src, unsigned n, volatile unsigned *fence);
static int cmd_sdma(void)
{
    struct amd_dev *d;
    int n, i, bad = 0;
    const char *why;
    unsigned *a, *b, *f;
    if (!amd_open(&d, &n, &why))
        return 1;
    if (getenv("AMD_DUMMY"))
        amd_alloc(&d[0], 4096, AMD_MEM_HOST);
    a = (unsigned *)amd_alloc(&d[0], 4096, AMD_MEM_HOST);
    fprintf(stderr, "a %p\n", (void *)a);
    b = (unsigned *)amd_alloc(&d[0], 4096, AMD_MEM_HOST);
    f = (unsigned *)amd_alloc(&d[0], 4096, AMD_MEM_HOST);
    for (i = 0; i < 1024; i++)
        a[i] = (unsigned)i * 3u, b[i] = 0;
    f[0] = 0;
    amd_sdma_test(&d[0], b, a, 4096, f);
    for (i = 0; i < 1024; i++)
        bad += b[i] != (unsigned)i * 3u;
    printf("sdma copy: %d wrong\n", bad);
    if (getenv("AMD_TWICE")) {
        for (i = 0; i < 1024; i++)
            b[i] = 0;
        f[0] = 0;
        amd_sdma_test(&d[0], b, a, 4096, f);
        for (bad = i = 0; i < 1024; i++)
            bad += b[i] != (unsigned)i * 3u;
        printf("sdma copy again: %d wrong\n", bad);
    }
    return bad != 0;
}

static int cmd_info(void)
{
    struct amd_dev *d;
    int n, i;
    const char *why;
    if (!amd_open(&d, &n, &why)) {
        printf("no GPU: %s\n", why);
        return 1;
    }
    for (i = 0; i < n; i++)
        printf("%d: %s gpu_id %u node %u, %u CUs, wave%u, LDS %u KB, %llu MB local, %u MHz, gpuvm %#llx-%#llx, cwsr %#x ctl %#x\n", i,
               d[i].name, d[i].gpu_id, d[i].node, d[i].cu_count, d[i].wave_size, d[i].lds_kb, d[i].local_mem >> 20, d[i].max_engine_clk,
               d[i].gpuvm_base, d[i].gpuvm_limit, d[i].cwsr_size, d[i].ctl_stack_size);
    return 0;
}

/* amdtool ptx GFXV FILE...: compiles the kernels of PTX texts (PG_LIST=1: the code) */
static int cmd_ptx(unsigned gfxv, char **files, int n)
{
    struct gcn_target t;
    struct pg_program p;
    char why[256];
    const char **texts = (const char **)calloc((size_t)n + 1, sizeof(char *));
    int i;
    if (!gcn_target_of(gfxv, &t))
        return fprintf(stderr, "amdtool: no target %u\n", gfxv), 1;
    for (i = 0; i < n; i++)
        if (!(texts[i] = slurp(files[i])))
            return fprintf(stderr, "amdtool: no %s\n", files[i]), 1;
    if (!pg_compile(&t, texts, n, &p, why)) {
        fprintf(stderr, "amdtool: %s\n", why);
        return 1;
    }
    for (i = 0; i < p.nk; i++)
        printf("%s: %d bytes, %d VGPRs, lds %u, frame %u, kernarg %u+%u\n", p.k[i].name, p.k[i].size - 256, p.k[i].nvgpr, p.k[i].lds, p.k[i].frame, p.k[i].hidden, 56);
    if (getenv("PG_OUT")) { /* the HSA code object, read back to see that it is the same */
        unsigned char *b;
        size_t sz;
        struct pg_program q;
        FILE *f = fopen(getenv("PG_OUT"), "wb");
        pg_save(&p, &b, &sz);
        if (!f || fwrite(b, 1, sz, f) != sz)
            return fprintf(stderr, "amdtool: cannot write %s\n", getenv("PG_OUT")), 1;
        fclose(f);
        if (!pg_load(b, sz, &q) || q.nk != p.nk)
            return fprintf(stderr, "amdtool: the code object does not load\n"), 1;
        for (i = 0; i < p.nk; i++)
            if (q.k[i].size != p.k[i].size || memcmp(q.k[i].code, p.k[i].code, (size_t)p.k[i].size) || strcmp(q.k[i].name, p.k[i].name))
                return fprintf(stderr, "amdtool: %s differs when loaded\n", p.k[i].name), 1;
        pg_free(&q);
        free(b);
    }
    pg_free(&p);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 4 && !strcmp(argv[1], "ptx"))
        return cmd_ptx((unsigned)atoi(argv[2]), argv + 3, argc - 3);
    atexit(amd_close);
    if (argc >= 3 && !strcmp(argv[1], "enc"))
        return cmd_enc(argv[2], argc > 3 ? argv[3] : 0);
    if (argc >= 2 && !strcmp(argv[1], "run-vadd"))
        return cmd_run_vadd(argc > 2 ? argv[2] : 0);
    if (argc >= 2 && !strcmp(argv[1], "sdma"))
        return cmd_sdma();
    if (argc >= 2 && !strcmp(argv[1], "info"))
        return cmd_info();
    fprintf(stderr, "usage: amdtool enc FILE [gfxv] | run-vadd [ASM] | info\n");
    return 2;
}

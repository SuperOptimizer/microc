/* pxtool.c - px.h from the command line.
 *   pxtool rt FILE...   parse each PTX file and write every body back: with white space and comments taken
 *                       out, the bodies must stand in the file as they were (the test that nothing is lost)
 *   pxtool ops FILE...  the opcodes of the files with their counts
 *   pxtool shapes FILE...  the statements by opcode and kinds of operands ("add.s32 r32,r32,i"), each with
 *                       its count and one example
 *   pxtool isel FILE... the instructions selected for each function (virtual registers), or what stops it;
 *                       at the end how many functions and statements were selected
 *   pxtool missing FILE...  the shapes of the statements that are not selected yet, with counts
 *   pxtool cc IN.cubin FILE.ptx OUT.cubin   the kernels of the PTX that are compiled here replace ptxas's in the
 *                       cubin made from it (px_cc.c); a line for each kernel
 *   pxtool asmrt        the output of `sasstool dis` on standard input: every instruction's text is assembled
 *                       again (px_asm) and must give the fields its words decode to */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "px.h"
#include "px_isel.h"
#include "px_asm.h"
#include "px_cc.h"
#include "px_elf.h"
#include "px_super.h"
#include "pass.h"
#include "sched.h"

static char *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    char *b;
    long sz;
    if (!f)
        return 0;
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = (char *)malloc((size_t)sz + 1);
    if (b && fread(b, 1, (size_t)sz, f) != (size_t)sz) {
        free(b);
        b = 0;
    }
    fclose(f);
    if (b) {
        b[sz] = 0;
        *n = (size_t)sz;
    }
    return b;
}

/* s without white space and comments, in place; the new length */
static size_t strip(char *s, size_t n)
{
    size_t i = 0, o = 0;
    while (i < n) {
        if (s[i] == '/' && i + 1 < n && s[i + 1] == '/') {
            while (i < n && s[i] != '\n')
                i++;
        } else if (s[i] == '/' && i + 1 < n && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/'))
                i++;
            i += 2;
        } else if (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')
            i++;
        else
            s[o++] = s[i++];
    }
    s[o] = 0;
    return o;
}

static const char *find(const char *h, size_t hn, const char *nd, size_t nn)
{
    size_t i;
    if (nn > hn)
        return 0;
    for (i = 0; i + nn <= hn; i++)
        if (h[i] == nd[0] && !memcmp(h + i, nd, nn))
            return h + i;
    return 0;
}

struct cnt {
    const char *name;
    const char *ex;
    long n;
};
static struct cnt *cnts;
static int ncnt, capcnt;

static unsigned hs(const char *a)
{
    unsigned h = 2166136261u;
    while (*a)
        h = (h ^ (unsigned char)*a++) * 16777619u;
    return h;
}

static int *cht;
static int chn;

static void count(const char *name, const char *ex)
{
    int i;
    unsigned h;
    if (4 * (ncnt + 1) > 3 * chn) {
        free(cht);
        chn = chn ? 4 * chn : 4096;
        cht = (int *)calloc((size_t)chn, sizeof(int));
        for (i = 0; i < ncnt; i++) {
            h = hs(cnts[i].name) & (unsigned)(chn - 1);
            while (cht[h])
                h = (h + 1) & (unsigned)(chn - 1);
            cht[h] = i + 1;
        }
    }
    h = hs(name) & (unsigned)(chn - 1);
    while (cht[h]) {
        if (!strcmp(cnts[cht[h] - 1].name, name)) {
            cnts[cht[h] - 1].n++;
            return;
        }
        h = (h + 1) & (unsigned)(chn - 1);
    }
    cht[h] = ncnt + 1;
    if (ncnt == capcnt) {
        capcnt = capcnt ? 2 * capcnt : 256;
        cnts = (struct cnt *)realloc(cnts, (size_t)capcnt * sizeof *cnts);
    }
    cnts[ncnt].name = strcpy((char *)malloc(strlen(name) + 1), name);
    cnts[ncnt].ex = ex ? strcpy((char *)malloc(strlen(ex) + 1), ex) : 0;
    cnts[ncnt++].n = 1;
}

static int cmpcnt(const void *a, const void *b)
{
    long d = ((const struct cnt *)b)->n - ((const struct cnt *)a)->n;
    return d > 0 ? 1 : d < 0 ? -1 : 0;
}

static const char *const rk[] = {"r8", "r16", "r32", "r64", "f32", "f64", "p", "r128", "r?"};

/* "add.s32 r32,r32,i" */
static void shape(const struct px_func *f, const struct px_stmt *s, char *b)
{
    int i, n = sprintf(b, "%s%s ", s->guard ? "@ " : "", s->name), depth = 0, left[8];
    for (i = s->op0; i < s->op0 + s->nop; i++) {
        const struct px_opnd *o = &f->op[i];
        switch (o->kind) {
        case PX_O_REG:
            n += sprintf(b + n, "%s%s%s", o->neg ? "!" : "", rk[f->reg[o->reg].kind], o->reg2 >= 0 ? "|p" : "");
            break;
        case PX_O_IMM:
            n += sprintf(b + n, "i");
            break;
        case PX_O_FIMM:
            n += sprintf(b + n, o->w == 4 ? "fi" : "di");
            break;
        case PX_O_SYM:
            n += sprintf(b + n, "sym");
            break;
        case PX_O_SREG:
            n += sprintf(b + n, "%s", o->sym);
            break;
        case PX_O_MEM:
            n += sprintf(b + n, "[%s%s]", o->reg >= 0 ? rk[f->reg[o->reg].kind] : (o->sym[0] >= '0' && o->sym[0] <= '9') ? "i" : "sym", o->hasoff ? "+i" : "");
            break;
        default:
            b[n++] = o->kind == PX_O_VEC ? '{' : '(';
            if (o->n && depth < 8) {
                left[depth++] = o->n + 1;
            } else
                b[n++] = o->kind == PX_O_VEC ? '}' : ')';
            b[n] = 0;
            if (o->n)
                goto next;
            break;
        }
        while (depth && --left[depth - 1] == 0) {
            b[n++] = '}';
            depth--;
        }
        if (depth && left[depth - 1] > 0 && i + 1 < s->op0 + s->nop)
            b[n++] = ',';
        else if (!depth && i + 1 < s->op0 + s->nop)
            b[n++] = ',';
        b[n] = 0;
        continue;
    next:
        if (depth)
            left[depth - 1]--;
    }
    b[n] = 0;
}

/* lines of sasstool dis: the address in a comment, the scheduling fields in brackets, the text, and the two
   words (upper, lower) in a comment */
static int asmrt_main(void)
{
    static char line[1024];
    long n = 0, bad = 0, unk = 0, hidden = 0;
    while (fgets(line, sizeof line, stdin)) {
        char *a = strstr(line, "/*"), *b, *t, *w;
        unsigned long pc, hi, lo;
        struct sass_insn in, got;
        const char *err;
        int k, same;
        if (!a || sscanf(a, "/*%lx*/", &pc) != 1)
            continue;
        t = strchr(a, ']');
        w = t ? strstr(t, "/*") : 0;
        if (!t || !w || sscanf(w, "/* %lx %lx */", &hi, &lo) != 2)
            continue;
        t++;
        while (*t == ' ')
            t++;
        *w = 0;
        b = w;
        while (b > t && b[-1] == ' ')
            *--b = 0;
        if (sass_decode(lo, hi, &in) != SASS_OK) {
            unk++;
            continue;
        }
        n++;
        if (!px_asm(t, pc, &got, &err)) {
            if (bad++ < 12)
                fprintf(stderr, "%s\n", err);
            count(sass_classes[in.cls].name, t);
            continue;
        }
        same = got.cls == in.cls && got.pg == in.pg && got.pg_not == in.pg_not && (!in.noyield || got.ex == in.ex);
        for (k = 0; same && k < sass_classes[in.cls].nf; k++)
            same = got.f[k] == in.f[k];
        if (!same) {
            /* fields the text does not show may differ: then the text of what was assembled is the same */
            char back[400];
            sass_print(&got, pc, back);
            if (!strcmp(back, t)) {
                hidden++;
                if (getenv("PX_ASMRT_V"))
                    fprintf(stderr, "other fields (%s read as %s): %s\n", sass_classes[in.cls].name, sass_classes[got.cls].name, t);
                continue;
            }
            if (bad++ < 12)
                fprintf(stderr, "differs (%s read as %s): %s\n", sass_classes[in.cls].name, sass_classes[got.cls].name, t);
            count(sass_classes[in.cls].name, t);
        }
    }
    {
        int i;
        for (i = 0; i < ncnt && i < 40; i++)
            printf("%8ld %s\t%s\n", cnts[i].n, cnts[i].name, cnts[i].ex);
    }
    printf("%ld instructions, %ld not assembled to the same text, %ld to the same text with other fields, %ld unknown to the tables\n", n, bad, hidden, unk);
    return bad != 0;
}

static long nmiss, nall;
static int cmpcnt(const void *a, const void *b);
static void shape(const struct px_func *f, const struct px_stmt *s, char *b);
static void survey(const struct px_func *f, const struct px_stmt *st, const char *why)
{
    char sh[PX_MAXLINE], line[PX_MAXLINE];
    (void)why;
    shape(f, st, sh);
    px_print(f, st, line);
    count(sh, line);
    nmiss++;
}

/* the other modules of the program (PX_LIB: files, colons between): where a call finds what its module lacks */
static struct px_module *libs[64];
static int nlibs;

static const struct px_func *find_fn(const char *name, const struct px_module **m)
{
    int i, k;
    char alt[300];
    /* (the device library as it is built: mcdw_<name>, mangled; the run time hands it out as __mcuda_<name>) */
    alt[0] = 0;
    if (!strncmp(name, "__mcuda_", 8) && strlen(name) < 200)
        sprintf(alt, "_Z%dmcdw_%s", (int)strlen(name + 8) + 5, name + 8);
    for (i = 0; i < nlibs; i++)
        for (k = 0; k < libs[i]->nfn; k++)
            if (libs[i]->fn[k].defined &&
                (!strcmp(libs[i]->fn[k].name, name) || (alt[0] && !strncmp(libs[i]->fn[k].name, alt, strlen(alt))))) {
                *m = libs[i];
                return &libs[i]->fn[k];
            }
    return 0;
}

static void read_libs(void)
{
    const char *e = getenv("PX_LIB");
    char name[1024];
    while (e && *e && nlibs < 64) {
        size_t n = strcspn(e, ":"), len;
        const char *err;
        char *text;
        if (n < sizeof name) {
            memcpy(name, e, n);
            name[n] = 0;
            text = slurp(name, &len);
            if (!text || !(libs[nlibs] = px_parse(text, len, &err)))
                fprintf(stderr, "pxtool: %s: %s\n", name, text ? err : "cannot read");
            else
                nlibs++;
        }
        e += n + (e[n] == ':');
    }
    px_isel_find = find_fn;
}

/* pxtool sass OUT.cubin FILE.s: a cubin of kernels written as instructions, one a line as nvdisasm prints them.
     .kernel NAME            a kernel begins; then, each optional,
     .param BYTES            one parameter (8, 4, 2 or 1; they lie from c[0x0][0x380] on, each aligned to its size)
     .maxntid X Y Z          the threads of a block
     .regs N                 R0 ... R<N-1> are named (otherwise: taken as 2)
     .shared BYTES           shared memory of its own
     .frame BYTES            local memory (R1 is the kernel's to set)
     .nosched                (anywhere) the instructions keep their fields: each waits for all before it
     .Lname:                 a place; an instruction names it as its last operand
   // and # begin a comment. Nothing is put in front of the instructions. */
struct skern {
    char name[128];
    char **line;
    int *lab; /* of each line: the label it is (index into labn), or -1 for an instruction */
    int nline;
    char (*labn)[64];
    int nlab;
    int psz[64], npar, regs;
    long shared, frame;
    unsigned ntid[3];
};
static struct skern *sk;
static int nsk;

static int sass_code(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err)
{
    static char eb[400];
    struct skern *k = 0;
    int i, j, n = 0, *labpos;
    (void)m;
    for (i = 0; i < nsk; i++)
        if (!strcmp(sk[i].name, f->name))
            k = &sk[i];
    if (!k) {
        *err = "no such kernel";
        return 0;
    }
    labpos = (int *)malloc(((size_t)k->nlab + 1) * sizeof *labpos);
    for (i = 0; i < k->nline; i++)
        if (k->lab[i] >= 0)
            labpos[k->lab[i]] = n;
        else
            n++;
    memset(out, 0, sizeof *out);
    out->n = n;
    out->nregs = k->regs < 2 ? 2 : k->regs;
    out->frame = k->frame;
    out->in = (struct sass_insn *)calloc((size_t)n + 1, sizeof *out->in);
    out->tgt = (int *)malloc(((size_t)n + 1) * sizeof *out->tgt);
    for (i = 0, n = 0; i < k->nline; i++) {
        char line[400], *p;
        if (k->lab[i] >= 0)
            continue;
        sprintf(line, "%.300s", k->line[i]);
        out->tgt[n] = -1;
        p = strrchr(line, ' ');
        if (p && p[1] == '.' && p[2] == 'L') {
            for (j = 0; j < k->nlab && strcmp(k->labn[j], p + 1); j++)
                ;
            if (j == k->nlab || labpos[j] >= out->n) {
                sprintf(eb, "%.100s: %.200s: no such place", k->name, k->line[i]);
                *err = eb;
                free(labpos);
                px_code_free(out);
                return 0;
            }
            out->tgt[n] = labpos[j];
            sprintf(p + 1, "0x%x", (unsigned)labpos[j] * 16);
        }
        if (!px_asm(line, (sass_u64)n * 16, &out->in[n], err)) {
            sprintf(eb, "%.100s: %.200s: %.80s", k->name, k->line[i], *err ? *err : "not assembled");
            *err = eb;
            free(labpos);
            px_code_free(out);
            return 0;
        }
        n++;
    }
    free(labpos);
    return 1;
}

static int sass_main(char **argv)
{
    size_t n, on;
    char *src = slurp(argv[3], &n), *p, *q, why[256];
    const char *tx[64];
    unsigned char *o;
    struct skern *k = 0;
    FILE *fo;
    int i, r, ln = 0;
    if (!src) {
        fprintf(stderr, "pxtool: cannot read %s\n", argv[3]);
        return 2;
    }
    for (p = src; *p; p = q) {
        char *e, *c;
        for (q = p; *q && *q != '\n'; q++)
            ;
        e = q;
        if (*q)
            q++;
        *e = 0;
        ln++;
        if ((c = strstr(p, "//")) != 0 || (c = strchr(p, '#')) != 0)
            *(e = c) = 0;
        while (*p == ' ' || *p == '\t')
            p++;
        while (e > p && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == ';'))
            *--e = 0;
        if (!*p)
            continue;
        if (!strncmp(p, ".kernel ", 8)) {
            sk = (struct skern *)realloc(sk, ((size_t)nsk + 1) * sizeof *sk);
            k = &sk[nsk++];
            memset(k, 0, sizeof *k);
            sprintf(k->name, "%.120s", p + 8);
            continue;
        }
        if (!strcmp(p, ".nosched")) {
            px_cubin_nosched = 1;
            continue;
        }
        if (!k) {
            fprintf(stderr, "pxtool: %s:%d: no .kernel yet\n", argv[3], ln);
            return 1;
        }
        if (!strncmp(p, ".param ", 7) && k->npar < 64)
            k->psz[k->npar++] = atoi(p + 7);
        else if (!strncmp(p, ".regs ", 6))
            k->regs = atoi(p + 6);
        else if (!strncmp(p, ".shared ", 8))
            k->shared = atol(p + 8);
        else if (!strncmp(p, ".frame ", 7))
            k->frame = atol(p + 7);
        else if (!strncmp(p, ".maxntid ", 9)) {
            k->ntid[1] = k->ntid[2] = 1;
            sscanf(p + 9, "%u %u %u", &k->ntid[0], &k->ntid[1], &k->ntid[2]);
        } else {
            k->line = (char **)realloc(k->line, ((size_t)k->nline + 1) * sizeof *k->line);
            k->lab = (int *)realloc(k->lab, ((size_t)k->nline + 1) * sizeof *k->lab);
            k->line[k->nline] = p;
            k->lab[k->nline] = -1;
            if (p[0] == '.' && p[1] == 'L' && e[-1] == ':' && e - p < 64) {
                e[-1] = 0;
                k->labn = (char (*)[64])realloc(k->labn, ((size_t)k->nlab + 1) * sizeof *k->labn);
                strcpy(k->labn[k->nlab], p);
                k->lab[k->nline] = k->nlab++;
            } else if (p[0] == '.') {
                fprintf(stderr, "pxtool: %s:%d: %s: not a directive\n", argv[3], ln, p);
                return 1;
            }
            k->nline++;
        }
    }
    if (!nsk || nsk > 64) {
        fprintf(stderr, "pxtool: %s: %d kernels (1 to 64 are taken)\n", argv[3], nsk);
        return 1;
    }
    /* (the head of each kernel as a PTX text of its own, so each has its own shared memory) */
    for (i = 0; i < nsk; i++) {
        char *t = (char *)malloc(4096 + 64 * 40), *w;
        int j;
        k = &sk[i];
        w = t + sprintf(t, ".version 9.1\n.target sm_120a\n.address_size 64\n");
        if (k->shared)
            w += sprintf(w, ".shared .align 16 .b8 sh_%s[%ld];\n", k->name, k->shared);
        w += sprintf(w, ".visible .entry %s(", k->name);
        for (j = 0; j < k->npar; j++)
            w += sprintf(w, "%s.param .u%d p%d", j ? ", " : "", k->psz[j] * 8, j);
        w += sprintf(w, ")");
        if (k->ntid[0])
            w += sprintf(w, " .maxntid %u, %u, %u", k->ntid[0], k->ntid[1], k->ntid[2]);
        sprintf(w, "\n{\n\tret;\n}\n");
        tx[i] = t;
    }
    px_cubin_code = sass_code;
    r = px_cubin(tx, nsk, &o, &on, stdout, why);
    if (r < 0) {
        fprintf(stderr, "pxtool: %s\n", why);
        return 1;
    }
    if (!(fo = fopen(argv[2], "wb")) || fwrite(o, 1, on, fo) != on || fclose(fo)) {
        fprintf(stderr, "pxtool: cannot write %s\n", argv[2]);
        return 2;
    }
    printf("%d kernels\n", r);
    return 0;
}

static int dry_timer(void *ctx, const unsigned char *img, size_t len, double *us)
{
    static unsigned long x = 12345;
    (void)ctx, (void)img, (void)len;
    x = x * 6364136223846793005ul + 1442695040888963407ul;
    *us = 1e-3 * (1.0 + (double)(x >> 40) / (double)(1ul << 24));
    return 0;
}

static int isel_main(int argc, char **argv)
{
    int a, i, j, quiet = getenv("PX_QUIET") != 0, sv = !strcmp(argv[1], "missing");
    long nfn = 0, ok = 0;
    if (sv) {
        px_isel_survey = survey;
        quiet = 1;
    }
    read_libs();
    for (a = 2; a < argc; a++) {
        size_t n;
        char *text = slurp(argv[a], &n), line[PX_MTEXT + 80];
        const char *err;
        struct px_module *m;
        if (!text || !(m = px_parse(text, n, &err))) {
            fprintf(stderr, "%s: %s\n", argv[a], text ? err : "cannot read");
            continue;
        }
        for (i = 0; i < m->nfn; i++) {
            struct px_mfunc *o;
            if (!m->fn[i].defined || !m->fn[i].entry)
                continue;
            nfn++;
            for (j = 0; j < m->fn[i].nst; j++)
                nall += m->fn[i].st[j].kind == PX_S_INSN;
            o = px_isel(m, &m->fn[i], &err);
            if (!o) {
                count(strncmp(err, "not selected yet: ", 18) ? err : "not selected yet", err);
                if (!quiet)
                    printf("%s: %s\n", m->fn[i].name, err);
                continue;
            }
            if (!sv && !px_ra(o, &err)) {
                printf("%s\n", err);
                px_mfree(o);
                continue;
            }
            ok++;
            if (!quiet) {
                printf("%s: // %d registers\n\tLDC R1, c[0x0][0x37c]\n", m->fn[i].name, o->nregs);
                if (o->uses_desc)
                    printf("\tLDCU.64 UR4, c[0x0][0x358]\n");
                for (j = 0; j < o->ni; j++) {
                    if (o->i[j].label >= 0)
                        printf(".L%d:\n", o->i[j].label);
                    if (!o->i[j].text[0])
                        continue;
                    px_mprint_phys(o, &o->i[j], line);
                    printf("\t%s\n", line);
                }
            }
            px_mfree(o);
        }
        px_free(m);
        free(text);
    }
    if (sv) {
        qsort(cnts, (size_t)ncnt, sizeof *cnts, cmpcnt);
        for (i = 0; i < ncnt; i++)
            printf("%8ld %s\t%s\n", cnts[i].n, cnts[i].name, cnts[i].ex);
        printf("%ld statements, %ld not selected (%d shapes)\n", nall, nmiss, ncnt);
        return 0;
    }
    printf("%ld functions, %ld selected\n", nfn, ok);
    return 0;
}

int main(int argc, char **argv)
{
    int a, bad = 0, ops, shapes;
    long nfn = 0, nst = 0;
    /* (SASS_SM=86 and the like: code for Ampere / Ada; default sm_120) */
    if (getenv("SASS_SM") && !sass_set_sm(atoi(getenv("SASS_SM")))) {
        fprintf(stderr, "pxtool: SASS_SM=%s: no tables for it\n", getenv("SASS_SM"));
        return 2;
    }
    if (argc == 5 && !strcmp(argv[1], "cc")) {
        size_t n, pn, on;
        char *img = slurp(argv[2], &n), *ptx = slurp(argv[3], &pn), why[256];
        unsigned char *o;
        FILE *fo;
        int r;
        if (!img || !ptx) {
            fprintf(stderr, "pxtool: cannot read the cubin or the PTX\n");
            return 2;
        }
        read_libs();
        r = px_install((const unsigned char *)img, n, ptx, pn, &o, &on, stdout, why);
        if (r < 0) {
            fprintf(stderr, "pxtool: %s\n", why);
            return 1;
        }
        if (!(fo = fopen(argv[4], "wb")) || fwrite(o, 1, on, fo) != on || fclose(fo)) {
            fprintf(stderr, "pxtool: cannot write %s\n", argv[4]);
            return 2;
        }
        printf("%d kernels are ours\n", r);
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "elf")) {
        /* pxtool elf OUT.cubin FILE.ptx...: a cubin of our own from the texts (px_elf.c) */
        const char *tx[64];
        size_t on, n;
        unsigned char *o;
        char why[256];
        FILE *fo;
        int nt = 0, r;
        for (a = 3; a < argc && nt < 64; a++)
            if (!(tx[nt++] = slurp(argv[a], &n))) {
                fprintf(stderr, "pxtool: cannot read %s\n", argv[a]);
                return 2;
            }
        read_libs();
        r = px_cubin(tx, nt, &o, &on, stdout, why);
        if (r < 0) {
            fprintf(stderr, "pxtool: %s\n", why);
            return 1;
        }
        if (!(fo = fopen(argv[2], "wb")) || fwrite(o, 1, on, fo) != on || fclose(fo)) {
            fprintf(stderr, "pxtool: cannot write %s\n", argv[2]);
            return 2;
        }
        printf("%d kernels\n", r);
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "bench")) {
        /* pxtool bench OUTDIR FILE.ptx...: each text alone a cubin, as the run time makes a kernel's (px_cubin, no
           log), written to OUTDIR/NAME.cubin (OUTDIR "-": none); the processor time of each and the sum. What the
           speed of the assembler is measured on (nwc's kernels: MCUDA_SASS_BISECT_DUMP) and its output compared
           byte for byte before and after a change. BENCH_REPS=n: each n times (the last one written). */
        int reps = getenv("BENCH_REPS") ? atoi(getenv("BENCH_REPS")) : 1, nk = 0, nbad = 0, k;
        double tot = 0, mx = 0;
        for (a = 3; a < argc; a++) {
            size_t n, on = 0;
            char *t = slurp(argv[a], &n), why[256], out[2048];
            const char *tx[1], *base = strrchr(argv[a], '/') ? strrchr(argv[a], '/') + 1 : argv[a];
            unsigned char *o = 0;
            clock_t c0;
            double dt;
            int r = -1;
            FILE *fo;
            if (!t) {
                fprintf(stderr, "pxtool: cannot read %s\n", argv[a]);
                return 2;
            }
            tx[0] = t;
            c0 = clock();
            for (k = 0; k < (reps > 0 ? reps : 1); k++) {
                if (o)
                    free(o);
                o = 0;
                why[0] = 0;
                r = px_cubin(tx, 1, &o, &on, 0, why);
            }
            dt = (double)(clock() - c0) / CLOCKS_PER_SEC / (reps > 0 ? reps : 1);
            tot += dt;
            if (dt > mx)
                mx = dt;
            nk++;
            printf("%-40s %9.3f ms %s\n", base, dt * 1e3, r < 0 ? why : "");
            if (r < 0)
                nbad++;
            else if (strcmp(argv[2], "-")) {
                sprintf(out, "%.1000s/%.1000s.cubin", argv[2], base);
                if (!(fo = fopen(out, "wb")) || fwrite(o, 1, on, fo) != on || fclose(fo)) {
                    fprintf(stderr, "pxtool: cannot write %s\n", out);
                    return 2;
                }
            }
            free(o);
            free(t);
        }
        printf("bench: %d texts, %d refused, %.3f s, %.3f ms a text, largest %.3f ms\n", nk, nbad, tot, nk ? tot * 1e3 / nk : 0.0, mx * 1e3);
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "superdry")) {
        /* pxtool superdry KERNEL FILE.ptx...: the whole search with a timer that runs nothing (every candidate is
           made: a test of the search's own code) */
        const char *tx[64];
        size_t n;
        char why[256];
        int nt = 0, r;
        struct px_super_opt so;
        struct px_super_res res;
        for (a = 3; a < argc && nt < 64; a++)
            if (!(tx[nt++] = slurp(argv[a], &n))) {
                fprintf(stderr, "pxtool: cannot read %s\n", argv[a]);
                return 2;
            }
        read_libs();
        memset(&so, 0, sizeof so);
        so.secs = 1, so.chains = 2, so.knobs = 1, so.ctl = 1, so.seed = 1, so.verbose = 1;
        why[0] = 0;
        r = px_super(tx, nt, argv[2], &so, dry_timer, 0, &res, why);
        printf("px_super: %d (%s), %d tried, best %s\n", r, why, res.tried, res.label);
        return r != 0;
    }
    if (argc >= 6 && !strcmp(argv[1], "super")) {
        /* pxtool super OUT.cubin KERNEL SECS FILE.ptx...: the superoptimiser's static part (px_super.c): KERNEL's code
           reordered by annealing for SECS against the cost model, into a cubin */
        const char *tx[64];
        size_t on, n;
        unsigned char *o;
        char why[256];
        FILE *fo;
        double b, af;
        int nt = 0;
        for (a = 5; a < argc && nt < 64; a++)
            if (!(tx[nt++] = slurp(argv[a], &n))) {
                fprintf(stderr, "pxtool: cannot read %s\n", argv[a]);
                return 2;
            }
        read_libs();
        why[0] = 0;
        if (px_super_static(tx, nt, argv[3], atof(argv[4]), 1, &b, &af, &o, &on, why) < 0) {
            fprintf(stderr, "pxtool: %s\n", why);
            return 1;
        }
        if (!(fo = fopen(argv[2], "wb")) || fwrite(o, 1, on, fo) != on || fclose(fo)) {
            fprintf(stderr, "pxtool: cannot write %s\n", argv[2]);
            return 2;
        }
        printf("cost %.0f -> %.0f\n", b, af);
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "hazard")) {
        /* pxtool hazard CUBIN...: hazard.c's check of each code section; "hazard-file FILE N" each, 1 if any */
        int a2, bad = 0;
        for (a2 = 2; a2 < argc; a2++) {
            size_t len;
            char *img = slurp(argv[a2], &len), why[256];
            struct cubin cu;
            int i2, nv = 0;
            if (!img || cubin_read((const unsigned char *)img, len, &cu, why)) {
                printf("hazard-file %s unreadable\n", argv[a2]);
                free(img);
                bad = 1;
                continue;
            }
            for (i2 = 1; i2 < cu.nsec; i2++) {
                struct cu_sec *s2 = &cu.sec[i2];
                struct sp_func f2;
                if (s2->type != CU_SHT_PROGBITS || !(s2->flags & CU_SHF_EXEC) || (s2->flags & CU_SHF_MERC) || !s2->size) continue;
                if (sp_lift(&cu, i2, &f2, why)) continue;
                nv += ss_hazard(&f2, stdout, argv[a2]);
                sp_free(&f2);
            }
            printf("hazard-file %s %d\n", argv[a2], nv);
            bad |= nv != 0;
            cubin_free(&cu);
            free(img);
        }
        return bad;
    }
    if (argc == 4 && !strcmp(argv[1], "sass"))
        return sass_main(argv);
    if (argc >= 2 && !strcmp(argv[1], "asmrt"))
        return asmrt_main();
    if (argc >= 3 && (!strcmp(argv[1], "isel") || !strcmp(argv[1], "missing")))
        return isel_main(argc, argv);
    if (argc < 3 || (strcmp(argv[1], "rt") && strcmp(argv[1], "ops") && strcmp(argv[1], "shapes"))) {
        fprintf(stderr, "usage: pxtool rt FILE... | ops FILE... | shapes FILE...\n");
        return 2;
    }
    shapes = !strcmp(argv[1], "shapes");
    ops = !strcmp(argv[1], "ops") || shapes;
    for (a = 2; a < argc; a++) {
        size_t n, sn, cap = 1 << 16, len;
        char *text = slurp(argv[a], &n), *buf, line[PX_MAXLINE];
        const char *err, *at;
        struct px_module *m;
        int i, j;
        if (!text) {
            fprintf(stderr, "%s: cannot read\n", argv[a]);
            bad++;
            continue;
        }
        m = px_parse(text, n, &err);
        if (!m) {
            fprintf(stderr, "%s: %s\n", argv[a], err);
            bad++;
            free(text);
            continue;
        }
        sn = strip(text, n);
        at = text;
        buf = (char *)malloc(cap);
        for (i = 0; i < m->nfn; i++) {
            const struct px_func *f = &m->fn[i];
            if (!f->defined)
                continue;
            nfn++;
            len = 0;
            for (j = 0; j < f->nst; j++) {
                int k = px_print(f, &f->st[j], line);
                if (f->st[j].kind == PX_S_INSN) {
                    nst++;
                    if (shapes) {
                        char sh[PX_MAXLINE];
                        shape(f, &f->st[j], sh);
                        count(sh, line);
                    } else if (ops)
                        count(f->st[j].name, 0);
                }
                if (len + (size_t)k + 1 > cap) {
                    cap *= 2;
                    buf = (char *)realloc(buf, cap);
                }
                memcpy(buf + len, line, (size_t)k);
                len += (size_t)k;
            }
            if (ops)
                continue;
            len = strip(buf, len);
            {
                const char *hit = find(at, sn - (size_t)(at - text), buf, len);
                if (!hit) {
                    /* where it first differs from the body that begins after the function's name */
                    fprintf(stderr, "%s: %s: body not as written\n", argv[a], f->name);
                    {
                        size_t pl = len < 120 ? len : 120, k = 0;
                        const char *h = find(at, sn - (size_t)(at - text), buf, pl);
                        if (h) {
                            while (k < len && h[k] == buf[k])
                                k++;
                            fprintf(stderr, "  written: %.100s\n  read as: %.100s\n", h + (k > 30 ? k - 30 : 0), buf + (k > 30 ? k - 30 : 0));
                        }
                    }
                    bad++;
                } else
                    at = hit + len;
            }
        }
        free(buf);
        px_free(m);
        free(text);
    }
    if (ops) {
        int i;
        qsort(cnts, (size_t)ncnt, sizeof *cnts, cmpcnt);
        for (i = 0; i < ncnt; i++)
            printf("%8ld %s%s%s\n", cnts[i].n, cnts[i].name, cnts[i].ex ? "\t" : "", cnts[i].ex ? cnts[i].ex : "");
    }
    printf("%ld functions, %ld statements, %d bad\n", nfn, nst, bad);
    return bad != 0;
}

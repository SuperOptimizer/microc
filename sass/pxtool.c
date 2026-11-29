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
#include "px.h"
#include "px_isel.h"
#include "px_asm.h"
#include "px_cc.h"
#include "px_elf.h"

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

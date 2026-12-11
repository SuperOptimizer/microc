/* px_elf.c - the cubin itself: PTX text in, a file the driver loads out, with nothing of ptxas's in it.
 *
 * What is written is what a ptxas cubin has less what the driver does not ask for (the Mercury copies, the
 * debug frame): an ELF64 file of machine 190 with
 *
 *   .shstrtab .strtab .symtab
 *   .note.nv.tkinfo .note.nv.cuinfo        who made it, for which machine
 *   .nv.info                               of each kernel: registers, frame, least stack
 *   .nv.compat
 *   .nv.info.<kernel>                      its parameters, where its EXITs are, what the warp does together
 *   .nv.callgraph
 *   .text.<kernel>                         the instructions (px_compile), to a multiple of 128 bytes
 *   .nv.shared.<kernel>                    its shared variables (no bytes in the file)
 *   .nv.shared.reserved.0
 *   .nv.constant0.<kernel>                 bank 0: 0x380 bytes of the driver's, then the parameters
 *
 * and, when the module has them, .nv.constant3 (its .const variables, in the order they are declared),
 * .nv.constant4 with .rela.nv.constant4 (8 bytes for the address of each .global variable, which the driver
 * fills in), .nv.global.init (the .global variables with values) and .nv.global (those without), and the
 * segments as ptxas lays them out (docs/sass-sm120.md, section 3). Not written yet, and refused: variables
 * other than shared ones in a program of several texts (nothing here joins the modules' variables), and
 * values that are addresses. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "px_cc.h"
#include "px_asm.h"
#include "px_isel.h"
#include "px_elf.h"
#include "sched.h"

typedef unsigned long u64; /* LP64 */

struct buf {
    unsigned char *p;
    size_t n, cap;
};

static void put(struct buf *b, const void *d, size_t n)
{
    if (b->n + n > b->cap) {
        b->cap = (b->n + n) * 2 + 256;
        b->p = (unsigned char *)realloc(b->p, b->cap);
    }
    if (d)
        memcpy(b->p + b->n, d, n);
    else
        memset(b->p + b->n, 0, n);
    b->n += n;
}

static void putn(struct buf *b, u64 v, int bytes)
{
    unsigned char t[8];
    int i;
    for (i = 0; i < bytes; i++)
        t[i] = (unsigned char)(v >> (8 * i));
    put(b, t, (size_t)bytes);
}

struct sec {
    char *name;
    unsigned type, link, info, nameoff;
    u64 flags, align, entsize, size, off;
    struct buf d;
    int nobits;
};

struct elf {
    struct sec *s;
    int ns, caps;
    struct buf str; /* .strtab */
    struct buf sym; /* .symtab */
    int nsym;
};

static int new_sec(struct elf *e, const char *pre, const char *name, unsigned type, u64 flags, u64 align)
{
    struct sec *s;
    if (e->ns == e->caps) {
        e->caps = e->caps ? 2 * e->caps : 32;
        e->s = (struct sec *)realloc(e->s, (size_t)e->caps * sizeof *e->s);
    }
    s = &e->s[e->ns];
    memset(s, 0, sizeof *s);
    s->name = (char *)malloc(strlen(pre) + strlen(name) + 1);
    strcpy(s->name, pre);
    strcat(s->name, name);
    s->type = type;
    s->flags = flags;
    s->align = align;
    return e->ns++;
}

static int new_sym(struct elf *e, const char *name, unsigned info, unsigned other, unsigned shndx, u64 value, u64 size)
{
    putn(&e->sym, name ? e->str.n : 0, 4);
    if (name)
        put(&e->str, name, strlen(name) + 1);
    putn(&e->sym, info, 1);
    putn(&e->sym, other, 1);
    putn(&e->sym, shndx, 2);
    putn(&e->sym, value, 8);
    putn(&e->sym, size, 8);
    return e->nsym++;
}

/* an attribute record: fmt 2 a byte, 3 a 16-bit value, 4 n bytes that follow */
static void attr_val(struct buf *b, int fmt, int code, unsigned v)
{
    putn(b, (u64)fmt, 1);
    putn(b, (u64)code, 1);
    putn(b, v, 2);
}

static void attr_words(struct buf *b, int code, const unsigned *w, int n)
{
    int i;
    attr_val(b, 4, code, (unsigned)n * 4);
    for (i = 0; i < n; i++)
        putn(b, w[i], 4);
}

static long type_size(const char *t)
{
    return strstr(t, "64") ? 8 : strstr(t, "32") ? 4 : strstr(t, "16") ? 2 : 1;
}

struct kern {
    const struct px_module *m;
    const struct px_func *f;
    struct px_code code;
    int text, info, c0, shared; /* sections */
    int stext, sfn, sc0;        /* symbols */
    int ncall;                  /* calls of a function that is the driver's (vprintf) */
    long psize, shsize, shal;
};

/* a function that is the driver's: its address stands in bank 4 behind those of the global variables */
static long xslot_at;
static long xslot(const char *name)
{
    return strcmp(name, "vprintf") ? -1 : xslot_at;
}

/* (the two instructions of such a call, which the tables have no class for: LEPC and CALL.ABS by a register) */
static int raw_is(const struct sass_insn *in, unsigned op)
{
    return in->cls < 0 && (in->raw_lo & 0xfff) == op;
}

/* The values of a variable (after "=" in its declaration: a number or a list in braces; 0f / 0d: bits) into
   size bytes of d, each of esz bytes. 0 when one is not a number. */
static int init_bytes(const char *text, unsigned char *d, long size, long esz)
{
    const char *p = strchr(text, '=');
    long at = 0;
    if (!p)
        return 1;
    p++;
    for (;;) {
        u64 v;
        char *end;
        int k;
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '{' || *p == ',' || *p == '}')
            p++;
        if (!*p || *p == ';')
            return 1;
        if (p[0] == '0' && (p[1] == 'f' || p[1] == 'F' || p[1] == 'd' || p[1] == 'D'))
            v = strtoul(p + 2, &end, 16);
        else if (*p == '-')
            v = (u64)0 - strtoul(p + 1, &end, 0);
        else if (*p >= '0' && *p <= '9')
            v = strtoul(p, &end, 0);
        else
            return 0;
        if (at + esz > size)
            return 0;
        for (k = 0; k < esz; k++)
            d[at + k] = (unsigned char)(v >> (8 * k));
        at += esz;
        p = end;
    }
}

struct var {
    const struct px_var *v;
    int where; /* 1 .nv.global.init, 2 .nv.global, 3 .nv.constant3 */
    long off, size;
    int sym;
};

/* Operand reuse flags, as ptxas sets them: an instruction that reads register R in operand slot k (a, b, c: the
   template's {rk?.reuse}) followed by one that reads R in the same slot keeps R in the slot's reuse cache, and the
   second takes it from there, not from the register file (no bank conflict, less register-file energy). Set where
   the next instruction issues right after (it is no branch target, this one no branch and does not yield: the flags
   are the batch code otherwise), this one is not predicated, and writes no register R could be part of. PX_NOREUSE:
   none. */
static int reuse_slots(int cls, int *fld)
{
    const char *t = sass_classes[cls].fmt, *p;
    int k, n = 0;
    for (k = 0; k < 3; k++)
        fld[k] = -1;
    for (p = t; (p = strstr(p, "{r")) != 0; p++) {
        const char *q = p - 1;
        if (p[2] < '0' || p[2] > '2' || p[3] != '?')
            continue;
        if (q < t || *q != '}')
            continue;
        while (q > t && *q != '{')
            q--;
        if (*q == '{' && q[1] >= '0' && q[1] <= '9') {
            int f = atoi(q + 1);
            if (f < sass_classes[cls].nf && sass_classes[cls].f[f].kind == SASS_K_REG) {
                fld[p[2] - '0'] = f;
                n++;
            }
        }
    }
    return n;
}

static long px_reuse(struct sass_insn *in, const int *tgt, int n)
{
    char *target;
    int i, k, j;
    long set = 0;
    if (getenv("PX_NOREUSE") || n < 2)
        return 0;
    target = (char *)calloc((size_t)n, 1);
    for (i = 0; i < n; i++)
        if (tgt[i] >= 0 && tgt[i] < n)
            target[tgt[i]] = 1;
    for (i = 0; i + 1 < n; i++) {
        struct sass_insn *a = &in[i], *b = &in[i + 1];
        int fa[3], fb[3];
        if (a->cls < 0 || b->cls < 0 || target[i + 1] || tgt[i] >= 0 || !a->noyield || a->ex || a->pg != 7 || a->pg_not)
            continue;
        if (!reuse_slots(a->cls, fa) || !reuse_slots(b->cls, fb))
            continue;
        for (k = 0; k < 3; k++) {
            unsigned long r;
            int ok = 1;
            if (fa[k] < 0 || fb[k] < 0)
                continue;
            r = a->f[fa[k]];
            if (r >= 255 || b->f[fb[k]] != r)
                continue;
            /* (a register this one writes: any register field that is no reused source, and the three after it) */
            for (j = 0; j < sass_classes[a->cls].nf && ok; j++)
                if (sass_classes[a->cls].f[j].kind == SASS_K_REG && j != fa[0] && j != fa[1] && j != fa[2] &&
                    a->f[j] < 255 && r >= a->f[j] && r <= a->f[j] + 3)
                    ok = 0;
            if (ok) {
                a->ex |= 1u << k;
                set++;
            }
        }
    }
    free(target);
    return set;
}

static int starts(const char *line, const char *w)
{
    if (line[0] == '@') {
        const char *sp = strchr(line, ' ');
        if (sp)
            line = sp + 1;
    }
    return !strncmp(line, w, strlen(w));
}

/* (a function of another text of the program, for a call) */
static struct px_module **xprog;
static int nxprog;

static const struct px_func *xfind(const char *name, const struct px_module **m)
{
    int i, k;
    for (i = 0; i < nxprog; i++)
        for (k = 0; k < xprog[i]->nfn; k++)
            if (xprog[i]->fn[k].defined && !strcmp(xprog[i]->fn[k].name, name)) {
                *m = xprog[i];
                return &xprog[i]->fn[k];
            }
    return 0;
}

int (*px_cubin_code)(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err);
void (*px_cubin_post)(const struct px_func *f, struct px_code *c);
int px_cubin_nosched;

int px_elf_abi7;

int px_cubin(const char *const *text, int ntext, unsigned char **out, size_t *olen, FILE *log, char *why)
{
    const struct px_func *(*find0)(const char *, const struct px_module **) = px_isel_find;
    long (*gslot0)(const char *) = px_isel_gslot;
    static const unsigned char compat[] = {0x02, 0x09, 0x01, 0x00, 0x02, 0x02, 0x01, 0x00, 0x03, 0x0d, 0x01, 0x01, 0x03, 0x07, 0x01, 0x01,
                                           0x02, 0x03, 0x00, 0x00, 0x04, 0x0b, 0x08, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    /* (sm_100 / sm_103: what ptxas writes there for most kernels: no attribute 7, 0 in 0xb's eight bytes) */
    static const unsigned char compat10x[] = {0x02, 0x09, 0x01, 0x00, 0x02, 0x02, 0x01, 0x00, 0x03, 0x0d, 0x01, 0x01, 0x02, 0x03, 0x00, 0x00,
                                              0x04, 0x0b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    static const char tool[] = "mcc px", descr[] = "microc sass/px_elf.c", build[] = "";
    /* (sm_80 .. sm_89: what ptxas writes for them differs in the machine's number, the place of the parameters
       (0x160), no shared memory reserved below the variables, no .nv.compat, and a few attributes) */
    int sm8x = SASS_SM8X, cb0 = sm8x ? 0x160 : 0x380;
    char opts[24];
    struct px_module *mod[64];
    struct kern *k = 0;
    struct elf e;
    struct buf o, shstr;
    const char *err = 0;
    int nmod = 0, nk = 0, i, j, t, r = -1, tk, cu, ninfo, compat_s, cg, resv, ssmem_alias;
    u64 off, shoff, phoff;
    int segfirst[4], seglast[4], segfl[4], nseg = 0, nload = 0;
    struct var *va = 0;
    int nva = 0, ng = 0, nx = 0, sx = 0, rela4 = 0, c4 = 0, c3 = 0, gi = 0, gb = 0;
    long sz3 = 0, szi = 0, szb = 0;
    sprintf(opts, "-arch sm_%d%s ", sass_sm, sm8x ? "" : "a");
    memset(&e, 0, sizeof e);
    memset(&o, 0, sizeof o);
    memset(&shstr, 0, sizeof shstr);
    *out = 0;
    *olen = 0;
    for (t = 0; t < ntext && t < 64; t++) {
        if (!(mod[nmod] = px_parse(text[t], strlen(text[t]), &err))) {
            sprintf(why, "%.200s", err);
            goto done;
        }
        nmod++;
    }
    for (t = 0; t < nmod; t++) {
        for (i = 0; i < mod[t]->nvar; i++)
            if (!strstr(mod[t]->var[i].space, ".shared")) {
                const struct px_var *v = &mod[t]->var[i];
                long esz = type_size(v->type), al = v->align ? (long)v->align : esz, *at;
                if (nmod > 1) {
                    sprintf(why, "variable %.100s: a program of several texts with variables is not written yet", v->name);
                    goto done;
                }
                va = (struct var *)realloc(va, ((size_t)nva + 1) * sizeof *va);
                va[nva].v = v;
                va[nva].size = esz * (v->count ? (long)v->count : 1);
                va[nva].where = strstr(v->space, ".const") ? 3 : v->hasinit ? 1 : 2;
                if (va[nva].where != 3 && !strstr(v->space, ".global")) {
                    sprintf(why, "variable %.100s: neither shared, global nor constant", v->name);
                    goto done;
                }
                at = va[nva].where == 3 ? &sz3 : va[nva].where == 1 ? &szi : &szb;
                *at = (*at + al - 1) / al * al;
                va[nva].off = *at;
                *at += va[nva].size;
                ng += va[nva].where != 3;
                nva++;
            }
        for (i = 0; i < mod[t]->nfn; i++)
            if (mod[t]->fn[i].defined && mod[t]->fn[i].entry)
                nk++;
    }
    if (!nk) {
        sprintf(why, "no kernel");
        goto done;
    }
    xprog = mod;
    nxprog = nmod;
    if (nmod > 1)
        px_isel_find = xfind;
    px_isel_gslot = 0;
    xslot_at = 8L * ng;
    px_isel_xslot = xslot;
    k = (struct kern *)calloc((size_t)nk, sizeof *k);
    nk = 0;
    for (t = 0; t < nmod; t++)
        for (i = 0; i < mod[t]->nfn; i++)
            if (mod[t]->fn[i].defined && mod[t]->fn[i].entry) {
                const struct px_func *f = &mod[t]->fn[i];
                long po = 0, so = 0, xal = 1;
                int anysh = 0;
                k[nk].m = mod[t];
                k[nk].f = f;
                if (!(px_cubin_code ? px_cubin_code(mod[t], f, &k[nk].code, &err) : px_compile(mod[t], f, &k[nk].code, &err))) {
                    /* (PX_ELF_PARTIAL, for tests: the file without the kernels that are not compiled yet) */
                    if (getenv("PX_ELF_PARTIAL")) {
                        if (log)
                            fprintf(log, "px: %s: left out (%.200s)\n", f->name, err);
                        memset(&k[nk], 0, sizeof k[nk]);
                        continue;
                    }
                    sprintf(why, "%.240s", err);
                    goto done;
                }
                for (j = 0; j < f->npar; j++) {
                    long sz = type_size(f->par[j].type), al = f->par[j].align ? (long)f->par[j].align : sz;
                    po = (po + al - 1) / al * al + sz * (f->par[j].count ? (long)f->par[j].count : 1);
                }
                k[nk].psize = po;
                for (j = 0; j < k[nk].code.n; j++)
                    k[nk].ncall += raw_is(&k[nk].code.in[j], 0x343);
                nx += k[nk].ncall;
                /* (the shared variables of the module, as px_isel places them; ones sized at launch add nothing, but they
                   begin at a multiple of their alignment after the others (px_isel's shared_off), and the size given
                   here must reach that, as ptxas's does: the driver puts the launch's bytes after it) */
                k[nk].shal = 16;
                for (j = 0; j < mod[t]->nvar; j++) {
                    const struct px_var *v = &mod[t]->var[j];
                    long sz = type_size(v->type) * (v->count ? (long)v->count : 1), al = v->align ? (long)v->align : type_size(v->type);
                    anysh = 1;
                    if (!strstr(v->space, ".shared"))
                        continue;
                    if (al > k[nk].shal)
                        k[nk].shal = al;
                    if (strstr(v->space, ".extern")) {
                        if (al > xal)
                            xal = al;
                        continue;
                    }
                    so = (so + al - 1) / al * al + sz;
                }
                so = (so + xal - 1) / xal * xal;
                /* (with the 0x400 bytes below them that are the system's) */
                k[nk].shsize = anysh ? (sm8x ? 0 : 0x400) + so : 0;
                if (log)
                    fprintf(log, "px: %s: %d instructions, %d registers\n", f->name, k[nk].code.n, k[nk].code.nregs);
                nk++;
            }
    /* sections, in ptxas's order */
    new_sec(&e, "", "", 0, 0, 0);
    new_sec(&e, "", ".shstrtab", 3, 0, 1);
    new_sec(&e, "", ".strtab", 3, 0, 1);
    new_sec(&e, "", ".symtab", 2, 0, 8);
    tk = new_sec(&e, "", ".note.nv.tkinfo", 7, 0x02000000, 4);
    cu = new_sec(&e, "", ".note.nv.cuinfo", 7, 0x01000040, 4);
    ninfo = new_sec(&e, "", ".nv.info", 0x70000000, 0, 4);
    compat_s = sm8x ? 0 : new_sec(&e, "", ".nv.compat", 0x70000086, 0, 4);
    for (i = 0; i < nk; i++)
        k[i].info = new_sec(&e, ".nv.info.", k[i].f->name, 0x70000000, 0x40, 4);
    cg = new_sec(&e, "", ".nv.callgraph", 0x70000001, 0, 4);
    if (ng || nx) {
        rela4 = new_sec(&e, "", ".rela.nv.constant4", 4, 0x40, 8);
        c4 = new_sec(&e, "", ".nv.constant4", 1, 2, 8);
        e.s[rela4].link = 3;
        e.s[rela4].info = (unsigned)c4;
        e.s[rela4].entsize = 24;
    }
    if (sz3)
        c3 = new_sec(&e, "", ".nv.constant3", 1, 2, 4);
    for (i = 0; i < nk; i++)
        k[i].text = new_sec(&e, ".text.", k[i].f->name, 1, 6, 128);
    if (szi)
        gi = new_sec(&e, "", ".nv.global.init", 1, 3, 8);
    for (i = 0; i < nk; i++)
        k[i].shared = k[i].shsize ? new_sec(&e, ".nv.shared.", k[i].f->name, 8, 0x43, (u64)k[i].shal) : 0;
    resv = sm8x ? 0 : new_sec(&e, "", ".nv.shared.reserved.0", 8, 3, 1);
    if (szb) {
        gb = new_sec(&e, "", ".nv.global", 8, 3, 8);
        e.s[gb].nobits = 1;
        e.s[gb].size = (u64)szb;
    }
    for (i = 0; i < nk; i++)
        k[i].c0 = new_sec(&e, ".nv.constant0.", k[i].f->name, 1, 0x42, 4);
    e.s[3].link = 2;
    e.s[3].entsize = 24;
    e.s[cu].link = (unsigned)tk;
    e.s[cu].info = (unsigned)compat_s;
    e.s[ninfo].link = 3;
    e.s[cg].link = 3;
    e.s[cg].entsize = 8;
    if (resv) {
        e.s[resv].nobits = 1;
        e.s[resv].size = 0x40;
    }
    for (i = 0; i < nk; i++) {
        e.s[k[i].info].link = 3;
        e.s[k[i].info].info = (unsigned)k[i].text;
        e.s[k[i].text].link = 3;
        e.s[k[i].text].info = (unsigned)k[i].info;
        e.s[k[i].c0].info = (unsigned)k[i].text;
        if (k[i].shared) {
            e.s[k[i].shared].nobits = 1;
            e.s[k[i].shared].size = (u64)k[i].shsize;
            e.s[k[i].shared].info = (unsigned)k[i].text;
        }
    }
    /* symbols */
    putn(&e.str, 0, 1);
    new_sym(&e, 0, 0, 0, 0, 0, 0);
    new_sym(&e, ".note.nv.tkinfo", 3, 0, (unsigned)tk, 0, 0);
    new_sym(&e, ".note.nv.cuinfo", 3, 0, (unsigned)cu, 0, 0);
    for (i = 0; i < nk; i++)
        k[i].stext = new_sym(&e, e.s[k[i].text].name, 3, 0, (unsigned)k[i].text, 0, 0);
    for (i = 0; i < nk; i++)
        if (k[i].shared)
            new_sym(&e, e.s[k[i].shared].name, 3, 0, (unsigned)k[i].shared, 0, 0);
    if (!sm8x) {
        new_sym(&e, ".nv.reservedSmem.offset0", 0x21, 0, 0, 0x40, 4);
        ssmem_alias = new_sym(&e, "__nv_reservedSMEM_offset_0_alias", 0x20, 0xa0, (unsigned)resv, 0x40, 0);
        (void)ssmem_alias;
    }
    for (i = 0; i < nk && !sm8x; i++)
        if (k[i].shared) {
            new_sym(&e, ".nv.reservedSmem.cap", 0x21, 0, 0, 0x400, 4);
            break;
        }
    new_sym(&e, ".nv.callgraph", 3, 0, (unsigned)cg, 0, 0);
    if (gb)
        new_sym(&e, ".nv.global", 3, 0, (unsigned)gb, 0, 0);
    if (c4)
        new_sym(&e, ".nv.constant4", 3, 0, (unsigned)c4, 0, 0);
    if (gi)
        new_sym(&e, ".nv.global.init", 3, 0, (unsigned)gi, 0, 0);
    if (c3)
        new_sym(&e, ".nv.constant3", 3, 0, (unsigned)c3, 0, 0);
    /* the variables: their values, and for a global one the place of its address in bank 4 (as px_isel
       numbers them: in the order they are declared) */
    if (sz3)
        put(&e.s[c3].d, 0, (size_t)sz3);
    if (szi)
        put(&e.s[gi].d, 0, (size_t)szi);
    for (i = 0, j = 0; i < nva; i++) {
        const struct px_var *v = va[i].v;
        int sec = va[i].where == 3 ? c3 : va[i].where == 1 ? gi : gb;
        va[i].sym = new_sym(&e, v->name, strstr(v->space, ".extern") || strstr(v->space, ".visible") ? 0x11 : 0x01, 0, (unsigned)sec,
                            (u64)va[i].off, (u64)va[i].size);
        if (va[i].where != 2 && !init_bytes(v->text, e.s[sec].d.p + va[i].off, va[i].size, type_size(v->type))) {
            sprintf(why, "variable %.100s: a value that is not a number", v->name);
            goto done;
        }
        if (va[i].where != 3) {
            putn(&e.s[c4].d, 0, 8);
            putn(&e.s[rela4].d, (u64)j * 8, 8);
            putn(&e.s[rela4].d, (u64)va[i].sym << 32 | 2, 8);
            putn(&e.s[rela4].d, 0, 8);
            j++;
        }
    }
    if (nx) {
        sx = new_sym(&e, "vprintf", 0x12, 0, 0, 0, 0);
        putn(&e.s[c4].d, 0, 8);
        putn(&e.s[rela4].d, (u64)xslot_at, 8);
        putn(&e.s[rela4].d, (u64)sx << 32 | 2, 8);
        putn(&e.s[rela4].d, 0, 8);
    }
    for (i = 0; i < nk; i++)
        k[i].sfn = new_sym(&e, k[i].f->name, 0x12, 0x10, (unsigned)k[i].text, 0, 0); /* (the size below) */
    for (i = 0; i < nk; i++)
        k[i].sc0 = new_sym(&e, e.s[k[i].c0].name, 3, 0, (unsigned)k[i].c0, 0, 0);
    e.s[3].info = (unsigned)e.nsym;
    /* the notes */
    {
        struct buf *b = &e.s[tk].d;
        size_t d0;
        putn(b, 12, 4);
        putn(b, 0, 4); /* (the size of what follows the name: below) */
        putn(b, 2000, 4);
        put(b, "NVIDIA Corp\0", 12);
        d0 = b->n;
        putn(b, 2, 4);
        putn(b, 0, 4);
        putn(b, 1, 4);
        putn(b, sizeof tool, 4);
        putn(b, sizeof tool + sizeof descr, 4);
        putn(b, sizeof tool + sizeof descr + sizeof build, 4);
        putn(b, 0, 1);
        put(b, tool, sizeof tool);
        put(b, descr, sizeof descr);
        put(b, build, sizeof build);
        put(b, opts, strlen(opts) + 1);
        while (b->n & 3)
            putn(b, 0, 1);
        b->p[4] = (unsigned char)(b->n - d0);
        b->p[5] = (unsigned char)((b->n - d0) >> 8);
        b = &e.s[cu].d;
        putn(b, 12, 4);
        putn(b, 8, 4);
        putn(b, 1000, 4);
        put(b, "NVIDIA Corp\0", 12);
        putn(b, 2, 2);
        putn(b, (u64)sass_sm, 2);
        putn(b, 0x85, 4);
    }
    if (compat_s)
        put(&e.s[compat_s].d, SASS_SM10X ? compat10x : compat, SASS_SM10X ? sizeof compat10x : sizeof compat);
    for (i = 1; i <= 4; i++) {
        putn(&e.s[cg].d, 0, 4);
        putn(&e.s[cg].d, (u64)(unsigned)-i, 4);
        /* (who calls what is not here) */
        for (j = 0; i == 1 && j < nk; j++)
            if (k[j].ncall) {
                putn(&e.s[cg].d, (u64)k[j].sfn, 4);
                putn(&e.s[cg].d, (u64)sx, 4);
            }
    }
    for (i = 0; i < nk; i++) {
        const struct px_func *f = k[i].f;
        struct buf *b = &e.s[k[i].info].d, *tx = &e.s[k[i].text].d;
        unsigned w[3], *ex, *s2, *co, *on, *ww;
        int nex = 0, ns2 = 0, nco = 0, nww = 0, bar = 0, arv = -1, nsy = 0, async = 0, ncs = 0;
        unsigned *sy = (unsigned *)malloc(((size_t)k[i].code.n + 1) * 5 * sizeof *sy);
        long po = 0;
        char line[320];
        struct sass_insn nop;
        ex = (unsigned *)malloc(((size_t)k[i].code.n + 1) * 5 * sizeof *ex);
        s2 = ex + k[i].code.n + 1, co = s2 + k[i].code.n + 1, on = co + k[i].code.n + 1, ww = on + k[i].code.n + 1;
        if (!getenv("PX_NOSCHED") && !px_cubin_nosched) {
            /* (stall counts for arithmetic, sched.c, where everything drains otherwise; not where a line set
               the scoreboard itself: the mbarrier instructions) */
            long ns = 0;
            int own = 0;
            for (j = 0; j < k[i].code.n; j++)
                own |= k[i].code.in[j].wbar != 7 || k[i].code.in[j].rbar != 7 || k[i].code.in[j].wait;
            /* (a barrier named by a register - BAR.SYNC / BAR.ARV with our own marks - is the scheduler's to
               do: it drains there and makes the next writer of the register wait. The mbarrier instructions
               (SYNCS, FENCE) too: the scheduler gives every barrier out again and the TRYWAIT loops, the
               arrivals and the fences meet their readers as any other variable-latency result; kept as they
               came (every instruction draining) only with PX_NOSCHEDSYNCS - nwc's tcgen05 conv on the B300,
               64 channels at 64^3: 34.2 ms that way, 7.0 scheduled, ptxas 5.6. PX_NOSCHEDBAR: the barriers by
               register kept too) */
            if (own && !getenv("PX_NOSCHEDBAR") && !getenv("PX_NOSCHEDSYNCS"))
                own = 0;
            else if (own && !getenv("PX_NOSCHEDBAR")) {
                own = 0;
                for (j = 0; j < k[i].code.n && !own; j++) {
                    sass_print(&k[i].code.in[j], (sass_u64)j * 16, line);
                    own = starts(line, "SYNCS.") || starts(line, "FENCE") || strstr(line, " SYNCS.") != 0 || strstr(line, " FENCE") != 0;
                }
            }
            if (!own)
                ss_schedule_insns(k[i].code.in, k[i].code.tgt, k[i].code.n, &ns);
            if (!own)
                px_reuse(k[i].code.in, k[i].code.tgt, k[i].code.n);
            /* (the call of the driver's function: nothing is in flight when it goes, and it and the return
               address in front of it stall as ptxas has them, 5 and 7) */
            for (j = 0; j < k[i].code.n; j++)
                if (raw_is(&k[i].code.in[j], 0x343) || raw_is(&k[i].code.in[j], sm8x ? 0x34e : 0x94e)) {
                    struct sass_insn *xi = &k[i].code.in[j];
                    xi->raw_hi &= ~((((u64)1 << 20) - 1) << 41);
                    xi->raw_hi |= (u64)(raw_is(xi, 0x343) ? 0x1fff5 : 0x7e7) << 41;
                }
            if (px_cubin_post)
                px_cubin_post(f, &k[i].code);
        }
        for (j = 0; j < k[i].code.n; j++) {
            sass_u64 lo, hi;
            sass_encode(&k[i].code.in[j], &lo, &hi);
            putn(tx, lo, 8);
            putn(tx, hi, 8);
            sass_print(&k[i].code.in[j], (sass_u64)j * 16, line);
            if (starts(line, "EXIT"))
                ex[nex++] = (unsigned)j * 16;
            if (raw_is(&k[i].code.in[j], 0x343))
                sy[ncs++ + 4 * k[i].code.n + 4] = (unsigned)j * 16;
            if (starts(line, "S2R ") && strstr(line, "SR_CgaCtaId"))
                s2[ns2++] = (unsigned)j * 16;
            if (starts(line, "SHFL") || starts(line, "REDUX") || starts(line, "MATCH") || (starts(line, "VOTE") && !starts(line, "VOTEU"))) {
                co[nco] = (unsigned)j * 16;
                on[nco++] = 0xffffffffu;
            }
            /* (the mbarrier instructions but the arrival that expects bytes: a record each, with the kind and
               the register of the address, a uniform one or not) */
            if (starts(line, "SYNCS.") && !(starts(line, "SYNCS.ARRIVE.TRANS64 "))) {
                const char *ur = strstr(line, "[UR"), *rr = strstr(line, "[R");
                sy[nsy * 4] = (unsigned)j * 16;
                sy[nsy * 4 + 1] = rr ? (unsigned)atoi(rr + 2) : 0xff;
                sy[nsy * 4 + 2] = 0;
                sy[nsy * 4 + 3] = (starts(line, "SYNCS.EXCH") ? 0u : starts(line, "SYNCS.PHASECHK") ? 0xau : 1u) | 0x100u | (ur ? (unsigned)atoi(ur + 3) : 0xffu) << 16;
                nsy++;
            }
            if (starts(line, "STAS") || starts(line, "FENCE.VIEW"))
                async = 1;
            /* (arriving at a cluster's barrier: the NOP that the branch after it goes over) */
            if (starts(line, "UCGABAR_ARV"))
                arv = j + 2;
            if (j == arv && starts(line, "NOP")) {
                co[nco] = (unsigned)j * 16;
                on[nco++] = 0xffffffffu;
            }
            if (starts(line, "REDUX") || starts(line, "VOTEU"))
                ww[nww++] = (unsigned)j * 16;
            if (starts(line, "BAR")) {
                /* (the number of barriers: one more than the highest that is named) */
                const char *sp = strstr(line, " 0x"), *rg = strchr(line, ' ');
                /* (named by a register: any of the sixteen) */
                int id = rg && rg[1] == 'R' ? 15 : sp ? (int)strtol(sp + 1, 0, 16) : 0;
                if (id + 1 > bar)
                    bar = id + 1;
            }
        }
        if (!px_asm("NOP", 0, &nop, &err)) {
            sprintf(why, "%.200s", err);
            free(ex);
            goto done;
        }
        while (tx->n % 128) {
            sass_u64 lo, hi;
            sass_encode(&nop, &lo, &hi);
            putn(tx, lo, 8);
            putn(tx, hi, 8);
        }
        /* (the function's size, in the symbol written above) */
        {
            unsigned char *sp = e.sym.p + (size_t)k[i].sfn * 24 + 16;
            for (j = 0; j < 8; j++)
                sp[j] = (unsigned char)((u64)tx->n >> (8 * j));
        }
        w[0] = 3;
        attr_words(b, 0x66, w, 1);
        w[0] = 0x85;
        attr_words(b, 0x37, w, 1);
        /* the parameters, the last first: index and place, size */
        {
            long *offs = (long *)malloc(((size_t)f->npar + 1) * 2 * sizeof *offs), *szs = offs + f->npar + 1;
            for (j = 0; j < f->npar; j++) {
                long sz = type_size(f->par[j].type), al = f->par[j].align ? (long)f->par[j].align : sz;
                po = (po + al - 1) / al * al;
                offs[j] = po;
                szs[j] = sz * (f->par[j].count ? (long)f->par[j].count : 1);
                po += szs[j];
            }
            for (j = f->npar - 1; j >= 0; j--) {
                w[0] = 0;
                w[1] = (unsigned)j | (unsigned)offs[j] << 16;
                w[2] = 0x1f000u | (unsigned)szs[j] << 18;
                attr_words(b, 0x17, w, 3);
            }
            free(offs);
        }
        {
            /* (.reqnctapercluster: the blocks of a cluster) */
            const char *cl = f->attrs ? strstr(f->attrs, ".reqnctapercluster") : 0;
            if (cl) {
                char *e2;
                cl += 18;
                w[0] = (unsigned)strtoul(cl, &e2, 10);
                w[1] = *e2 == ',' ? (unsigned)strtoul(e2 + 1, &e2, 10) : 1;
                w[2] = *e2 == ',' ? (unsigned)strtoul(e2 + 1, &e2, 10) : 1;
                attr_words(b, 0x3d, w, 3);
            }
        }
        if (!sm8x)
            attr_val(b, 3, 0x50, 0);
        {
            /* (the registers a thread may have: what .maxntid and .minnctapersm leave of 65536, in eights,
               at most 255; px_ra.c keeps to it) */
            long thr = 1, lim = 0xff;
            int q;
            if (f->maxntid[0]) {
                for (q = 0; q < 3; q++)
                    if (f->maxntid[q])
                        thr *= (long)f->maxntid[q];
                thr = (thr + 31) / 32 * 32 * (f->minnctapersm ? (long)f->minnctapersm : 1);
                if (65536 / thr / 8 * 8 < lim)
                    lim = 65536 / thr / 8 * 8;
            }
            /* (not fewer than are named: px_compile's last try leaves .minnctapersm out) */
            if (lim < (long)k[i].code.nregs + 2)
                lim = ((long)k[i].code.nregs + 2 + 7) / 8 * 8 > 0xff ? 0xff : ((long)k[i].code.nregs + 2 + 7) / 8 * 8;
            attr_val(b, 3, 0x1b, (unsigned)lim);
        }
        if (bar)
            attr_val(b, 2, 0x4c, (unsigned)bar);
        if (ncs) {
            w[0] = (unsigned)sx;
            attr_words(b, 0x0f, w, 1);
        }
        attr_val(b, 3, 0x5f, sm8x ? 0 : 0x101);
        if (nww)
            attr_words(b, 0x31, ww, nww);
        if (nco) {
            attr_words(b, 0x29, on, nco);
            attr_words(b, 0x28, co, nco);
        }
        if (!sm8x)
            attr_val(b, 2, 0x4a, 0);
        if (ncs)
            attr_words(b, 0x46, sy + 4 * k[i].code.n + 4, ncs);
        if (nsy) {
            attr_words(b, 0x39, sy, nsy * 4);
            attr_val(b, 3, 0x38, async ? 2 : 1);
        }
        free(sy);
        if (ns2)
            attr_words(b, 0x1d, s2, ns2);
        attr_words(b, 0x1c, ex, nex);
        if (f->maxntid[0]) {
            w[0] = f->maxntid[0];
            w[1] = f->maxntid[1] ? f->maxntid[1] : 1;
            w[2] = f->maxntid[2] ? f->maxntid[2] : 1;
            attr_words(b, 0x05, w, 3);
        }
        w[0] = 0;
        attr_words(b, 0x1e, w, 1);
        attr_val(b, 3, 0x19, (unsigned)k[i].psize);
        w[0] = (unsigned)k[i].sc0;
        w[1] = (unsigned)cb0 | (unsigned)k[i].psize << 16;
        attr_words(b, 0x0a, w, 2);
        if (sm8x)
            attr_val(b, 1, 0x35, 0);
        else {
            w[0] = 0;
            attr_words(b, 0x36, w, 1);
            attr_val(b, 3, 0x6b, 1);
        }
        free(ex);
        /* the module's record of it */
        b = &e.s[ninfo].d;
        w[0] = (unsigned)k[i].sfn;
        w[1] = (unsigned)(k[i].code.nregs + 2 > 12 ? k[i].code.nregs + 2 : 12);
        attr_words(b, 0x2f, w, 2);
        w[1] = (unsigned)k[i].code.frame;
        attr_words(b, 0x11, w, 2);
        attr_words(b, 0x12, w, 2);
        put(&e.s[k[i].c0].d, 0, (size_t)(cb0 + k[i].psize));
    }
    /* names, then the places of everything */
    for (i = 0; i < e.ns; i++) {
        e.s[i].nameoff = (unsigned)shstr.n;
        put(&shstr, e.s[i].name, strlen(e.s[i].name) + 1);
    }
    put(&e.s[1].d, shstr.p, shstr.n);
    put(&e.s[2].d, e.str.p, e.str.n);
    put(&e.s[3].d, e.sym.p, e.sym.n);
    off = 64;
    for (i = 1; i < e.ns; i++) {
        struct sec *s = &e.s[i];
        if (!s->nobits)
            s->size = s->d.n;
        if (s->align > 1 && !s->nobits)
            off = (off + s->align - 1) / s->align * s->align;
        s->off = off;
        if (!s->nobits)
            off += s->size;
    }
    shoff = (off + 7) / 8 * 8;
    phoff = shoff + (u64)e.ns * 64;
    /* the file */
    /* (px_elf_abi7, Ampere / Ada for a driver before CUDA 13: ptxas 12's header, ELF OS ABI 0x33, ABI version 7, the flags
       sm | virtual sm << 16 | 64-bit addresses 0x400 | unified textures 0x100 - a 550 driver (CUDA 12.4) jumps into the
       middle of an instruction (SIGILL) on ptxas 13's header, ours too) */
    if (px_elf_abi7 && sm8x)
        put(&o, "\177ELF\2\1\1\63\7\0\0\0\0\0\0\0", 16);
    else
        put(&o, "\177ELF\2\1\1\101\10\0\0\0\0\0\0\0", 16);
    putn(&o, 2, 2);
    putn(&o, 190, 2);
    putn(&o, 1, 4);
    putn(&o, 0, 8);
    putn(&o, phoff, 8);
    putn(&o, shoff, 8);
    putn(&o, px_elf_abi7 && sm8x ? (unsigned)sass_sm | (unsigned)sass_sm << 16 | 0x500u
             : sm8x ? 0x06000004u | (unsigned)sass_sm << 8 : 0x06000002u | (unsigned)sass_sm << 8, 4);
    putn(&o, 64, 2);
    putn(&o, 56, 2);
    putn(&o, 0, 2); /* (the number of segments: below) */
    putn(&o, 64, 2);
    putn(&o, (u64)e.ns, 2);
    putn(&o, 1, 2);
    for (i = 1; i < e.ns; i++) {
        struct sec *s = &e.s[i];
        if (s->nobits)
            continue;
        if (o.n < s->off)
            put(&o, 0, (size_t)(s->off - o.n));
        put(&o, s->d.p, s->d.n);
    }
    if (o.n < shoff)
        put(&o, 0, (size_t)(shoff - o.n));
    for (i = 0; i < e.ns; i++) {
        struct sec *s = &e.s[i];
        putn(&o, s->nameoff, 4);
        putn(&o, s->type, 4);
        putn(&o, s->flags, 8);
        putn(&o, 0, 8);
        putn(&o, i ? s->off : 0, 8);
        putn(&o, s->size, 8);
        putn(&o, s->link, 4);
        putn(&o, s->info, 4);
        putn(&o, s->align, 8);
        putn(&o, s->entsize, 8);
    }
    /* segments: the table twice, then code, memory without bytes, constants */
    if (c4 || c3) {
        segfirst[nload] = c4 ? c4 : c3, seglast[nload] = c3 ? c3 : c4;
        segfl[nload++] = 4;
    }
    segfirst[nload] = k[0].text, seglast[nload] = k[nk - 1].text;
    segfl[nload++] = 5;
    segfirst[nload] = k[nk - 1].text + 1, seglast[nload] = k[0].c0 - 1;
    segfl[nload++] = 6;
    segfirst[nload] = k[0].c0, seglast[nload] = k[nk - 1].c0;
    segfl[nload++] = 4;
    nseg = 2 + nload;
    for (i = 0; i < 2; i++) {
        putn(&o, i ? 1 : 6, 4);
        putn(&o, 4, 4);
        putn(&o, phoff, 8);
        putn(&o, 0, 8);
        putn(&o, 0, 8);
        putn(&o, (u64)nseg * 56, 8);
        putn(&o, (u64)nseg * 56, 8);
        putn(&o, 8, 8);
    }
    for (i = 0; i < nload; i++) {
        u64 a = e.s[segfirst[i]].off, fsz = 0, msz = 0;
        for (j = segfirst[i]; j <= seglast[i]; j++) {
            if (e.s[j].nobits)
                msz += e.s[j].size;
            else
                fsz = e.s[j].off + e.s[j].size - a;
        }
        putn(&o, 1, 4);
        putn(&o, (u64)segfl[i], 4);
        putn(&o, a, 8);
        putn(&o, 0, 8);
        putn(&o, 0, 8);
        putn(&o, fsz, 8);
        putn(&o, fsz + msz, 8);
        putn(&o, 8, 8);
    }
    o.p[0x38] = (unsigned char)nseg;
    *out = o.p;
    *olen = o.n;
    o.p = 0;
    r = nk;
done:
    px_isel_find = find0;
    px_isel_gslot = gslot0;
    px_isel_xslot = 0;
    for (i = 0; i < nk && k; i++)
        if (k[i].code.in)
            px_code_free(&k[i].code);
    free(k);
    free(va);
    for (i = 0; i < e.ns; i++) {
        free(e.s[i].name);
        free(e.s[i].d.p);
    }
    free(e.s);
    free(e.str.p);
    free(e.sym.p);
    free(shstr.p);
    free(o.p);
    while (nmod)
        px_free(mod[--nmod]);
    return r;
}

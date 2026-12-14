/* pg_flat.c - a kernel as one list of statements: what it calls inlined (registers and labels of their own for each
   call), names resolved: kernel parameters, .param variables (a call's arguments and results, kept in registers),
   .local variables (places in the thread's frame), shared variables (places in LDS, given as the kernel first names
   them) and device globals (the program's table). */
#include "pgi.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void pg_fail(struct pg_ctx *c, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->why, 256, fmt, ap);
    va_end(ap);
    longjmp(c->fail, 1);
}

void *pg_grow(void *p, int n, int *cap, size_t sz)
{
    if (n < *cap)
        return p;
    *cap = *cap ? 2 * *cap : 64;
    while (*cap <= n)
        *cap *= 2;
    p = realloc(p, (size_t)*cap * sz);
    if (!p)
        abort();
    return p;
}

static int dwords(int kind)
{
    return kind == K_B64 || kind == K_F64 ? 2 : kind == K_B128 ? 4 : 1;
}

int pg_newvreg(struct pg_ctx *c, int kind)
{
    c->vr = (struct vreg *)pg_grow(c->vr, c->nvr, &c->cvr, sizeof *c->vr);
    c->vr[c->nvr].kind = (unsigned char)kind;
    c->vr[c->nvr].nd = (unsigned char)dwords(kind);
    return c->nvr++;
}

static int kind_of(int pxk)
{
    switch (pxk) {
    case PX_R_B8: return K_B8;
    case PX_R_B16: return K_B16;
    case PX_R_B32: return K_B32;
    case PX_R_B64: return K_B64;
    case PX_R_F32: return K_F32;
    case PX_R_F64: return K_F64;
    case PX_R_PRED: return K_PRED;
    case PX_R_B128: return K_B128;
    }
    return K_B32;
}

/* bytes of a PTX type (".u32" ...) */
static unsigned tsize(const char *t)
{
    int n;
    if (!t)
        return 4;
    t += *t == '.';
    if (!strcmp(t, "pred"))
        return 1;
    n = atoi(t + strcspn(t, "0123456789"));
    if (!strncmp(t, "f16x2", 5) || !strncmp(t, "bf16x2", 6))
        return 4;
    return n >= 8 ? (unsigned)n / 8 : 4;
}

/* ---- names in scope ---- */
struct name {
    const char *n;
    int sk, si;
};
struct inst {                /* one function being flattened (the kernel, or a call of a function) */
    const struct px_module *m;
    const struct px_func *f;
    int depth;
    int *rmap;               /* its registers' virtual registers */
    int *lmap;               /* its labels (statement index -> label id), by name */
    const char **lname;
    int nl;
    int *argpv, *retpv;      /* (a called function) its parameters' and results' .param variables */
    struct inst *parent;     /* the caller's */
    int cont;                /* the label after the call (ret goes there) */
    struct name *nm;         /* declared in its body, innermost last */
    int nnm, cnm;
    int *scope;              /* nnm at each open brace */
    int nscope, cscope;
};

/* the program's variables by name: globals (in c->prog->g) and shared ones */
static int find_global(struct pg_ctx *c, const char *n)
{
    int i;
    for (i = 0; i < c->prog->ng; i++)
        if (!strcmp(c->prog->g[i].name, n))
            return i;
    return -1;
}

/* the shared variables of all modules, by name (an index into these: c->shoff) */
struct shv { const char *name; unsigned size, align; int dyn; };
static struct shv *shvars;
static int nshv, cshv;

static int find_shared(struct pg_ctx *c, const char *n)
{
    int i;
    (void)c;
    for (i = 0; i < nshv; i++)
        if (!strcmp(shvars[i].name, n))
            return i;
    return -1;
}

static void collect_shared(struct pg_ctx *c)
{
    int mi, i;
    nshv = 0;
    for (mi = 0; mi < c->nmod; mi++)
        for (i = 0; i < c->mod[mi]->nvar; i++) {
            const struct px_var *v = &c->mod[mi]->var[i];
            if (!v->space || !strstr(v->space, ".shared"))
                continue;
            {
                int k = find_shared(c, v->name);
                unsigned sz = tsize(v->type) * (unsigned)(v->count ? v->count : 1);
                int dyn = strstr(v->space, ".extern") && !v->count;
                if (k >= 0) {
                    if (!strstr(v->space, ".extern") && !dyn) /* (the definition over a declaration) */
                        shvars[k].size = sz;
                    continue;
                }
                shvars = (struct shv *)pg_grow(shvars, nshv, &cshv, sizeof *shvars);
                shvars[nshv].name = v->name;
                shvars[nshv].size = dyn ? 0 : sz;
                shvars[nshv].align = v->align ? v->align : tsize(v->type);
                shvars[nshv].dyn = dyn;
                nshv++;
            }
        }
    c->shoff = (unsigned *)malloc((size_t)(nshv + 1) * sizeof *c->shoff);
    for (i = 0; i < nshv; i++)
        c->shoff[i] = ~0u;
}

static unsigned shared_place(struct pg_ctx *c, int k)
{
    if (shvars[k].dyn) {
        c->dynshared = 1;
        return ~0u; /* (where the static ones end: known after the whole kernel) */
    }
    if (c->shoff[k] == ~0u) {
        unsigned a = shvars[k].align ? shvars[k].align : 4;
        c->lds = (c->lds + a - 1) / a * a;
        c->shoff[k] = c->lds;
        c->lds += shvars[k].size;
    }
    return c->shoff[k];
}

static void declare(struct inst *I, const char *n, int sk, int si)
{
    I->nm = (struct name *)pg_grow(I->nm, I->nnm, &I->cnm, sizeof *I->nm);
    I->nm[I->nnm].n = n;
    I->nm[I->nnm].sk = sk;
    I->nm[I->nnm].si = si;
    I->nnm++;
}

static int new_pvar(struct pg_ctx *c, unsigned size)
{
    unsigned nd = (size + 3) / 4, k;
    int v;
    if (!nd)
        nd = 1;
    if (nd > 64)
        pg_fail(c, "a .param variable of %u bytes (more than 256 are not kept in registers)", size);
    /* (a register of its own for each dword: v, v + 1 ...) */
    v = pg_newvreg(c, K_B32);
    for (k = 1; k < nd; k++)
        pg_newvreg(c, K_B32);
    c->pv = (struct pvar *)pg_grow(c->pv, c->npv, &c->cpv, sizeof *c->pv);
    c->pv[c->npv].vreg = v;
    c->pv[c->npv].size = size;
    return c->npv++;
}

/* a declaration in a body: .param / .local / .shared; the rest (.reg, .pragma, .loc ...) means nothing here */
static void decl(struct pg_ctx *c, struct inst *I, const char *text)
{
    char sp[16], ty[16], nm[256];
    unsigned align = 0, count = 1;
    const char *p = text, *q;
    size_t k;
    while (*p == ' ' || *p == '\t')
        p++;
    if (strncmp(p, ".param", 6) && strncmp(p, ".local", 6) && strncmp(p, ".shared", 7))
        return;
    k = strcspn(p, " \t");
    snprintf(sp, sizeof sp, "%.*s", (int)k, p);
    p += k;
    ty[0] = 0;
    nm[0] = 0;
    for (;;) {
        while (*p == ' ' || *p == '\t')
            p++;
        if (!*p || *p == ';')
            break;
        k = strcspn(p, " \t;[=");
        if (!strncmp(p, ".align", 6)) {
            p += 6;
            while (*p == ' ')
                p++;
            align = (unsigned)strtoul(p, (char **)&q, 10);
            p = q;
            continue;
        }
        if (*p == '.' && !ty[0]) {
            snprintf(ty, sizeof ty, "%.*s", (int)k, p);
            p += k;
            continue;
        }
        if (*p == '.') { /* (.ptr, .v2 ...: not used by what writes the PTX this reads) */
            p += k;
            continue;
        }
        snprintf(nm, sizeof nm, "%.*s", (int)k, p);
        p += k;
        if (*p == '[') {
            count = (unsigned)strtoul(p + 1, 0, 10);
            p += strcspn(p, "]");
            if (*p)
                p++;
        }
        break;
    }
    if (!nm[0])
        return;
    {
        unsigned sz = tsize(ty) * (count ? count : 1);
        char *name = strdup(nm);
        if (!align)
            align = tsize(ty);
        if (!strcmp(sp, ".param"))
            declare(I, name, SY_PVAR, new_pvar(c, sz));
        else if (!strcmp(sp, ".local")) {
            c->frame = (c->frame + align - 1) / align * align;
            declare(I, name, SY_LOCAL, (int)c->frame);
            c->frame += sz;
            c->uses_local = 1;
        } else {
            /* (a shared variable of the function's own: its place now) */
            c->lds = (c->lds + align - 1) / align * align;
            declare(I, name, SY_SHARED, (int)c->lds);
            c->lds += sz;
        }
    }
}

static int lookup(struct pg_ctx *c, struct inst *I, const char *n, int *si)
{
    int i, k;
    for (i = I->nnm - 1; i >= 0; i--)
        if (!strcmp(I->nm[i].n, n)) {
            *si = I->nm[i].si;
            return I->nm[i].sk;
        }
    for (i = 0; i < I->f->npar; i++)
        if (I->f->par[i].name && !strcmp(I->f->par[i].name, n)) {
            if (I->depth == 0) {
                *si = i;
                return SY_KPARAM;
            }
            *si = I->argpv[i];
            return SY_PVAR;
        }
    for (i = 0; i < I->f->nret; i++)
        if (I->f->ret[i].name && !strcmp(I->f->ret[i].name, n)) {
            if (I->depth == 0)
                pg_fail(c, "a kernel with a result");
            *si = I->retpv[i];
            return SY_PVAR;
        }
    for (i = 0; i < I->nl; i++)
        if (!strcmp(I->lname[i], n)) {
            *si = I->lmap[i];
            return -1; /* a label */
        }
    k = find_shared(c, n);
    if (k >= 0) {
        unsigned off = shared_place(c, k);
        c->uses_lds = 1;
        if (off == ~0u) {
            *si = 0;
            return SY_DYNSHARED;
        }
        *si = (int)off;
        return SY_SHARED;
    }
    k = find_global(c, n);
    if (k >= 0) {
        *si = k;
        return SY_GLOBAL;
    }
    pg_fail(c, "%s: the name %s is not known", I->f->name, n);
    return 0;
}

static struct qop *newq(struct pg_ctx *c)
{
    c->q = (struct qop *)pg_grow(c->q, c->nq, &c->cq, sizeof *c->q);
    memset(&c->q[c->nq], 0, sizeof *c->q);
    c->q[c->nq].reg = c->q[c->nq].reg2 = -1;
    return &c->q[c->nq++];
}

static struct qst *newst(struct pg_ctx *c)
{
    c->st = (struct qst *)pg_grow(c->st, c->nst, &c->cst, sizeof *c->st);
    memset(&c->st[c->nst], 0, sizeof *c->st);
    c->st[c->nst].guard = -1;
    return &c->st[c->nst++];
}

/* the operand o of I's function as a flattened one (members of a vector follow it) */
static int topnd(struct pg_ctx *c, struct inst *I, const struct px_opnd *o)
{
    struct qop *q = newq(c);
    int at = (int)(q - c->q), sk, si;
    switch (o->kind) {
    case PX_O_REG:
        q->kind = Q_REG;
        q->reg = I->rmap[o->reg];
        q->reg2 = o->reg2 >= 0 ? I->rmap[o->reg2] : -1;
        q->neg = o->neg;
        break;
    case PX_O_IMM:
        q->kind = Q_IMM;
        q->v = (long long)o->v;
        break;
    case PX_O_FIMM:
        q->kind = Q_FIMM;
        q->w = o->w;
        q->v = (long long)o->v;
        break;
    case PX_O_SREG:
        q->kind = Q_SREG;
        q->s = o->sym;
        break;
    case PX_O_SYM:
        sk = lookup(c, I, o->sym, &si);
        q = &c->q[at];
        if (sk < 0) {
            q->kind = Q_LAB;
            q->si = si;
        } else {
            q->kind = Q_SYM;
            q->sk = sk;
            q->si = si;
            q->v = o->off;
        }
        break;
    case PX_O_MEM:
        q->kind = Q_MEM;
        q->v = o->off;
        if (o->reg >= 0)
            q->reg = I->rmap[o->reg];
        else if (o->sym) {
            sk = lookup(c, I, o->sym, &si);
            q = &c->q[at];
            if (sk < 0)
                pg_fail(c, "a label as an address");
            q->sk = sk;
            q->si = si;
        } else
            q->sk = SY_NONE; /* [integer] */
        break;
    case PX_O_VEC: {
        int i;
        q->kind = Q_VEC;
        q->n = o->n;
        for (i = 0; i < o->n; i++)
            topnd(c, I, o + 1 + i);
        break;
    }
    default:
        pg_fail(c, "%s: an operand list where it is not a call", I->f->name);
    }
    return at;
}

/* the top-level operands of a statement */
static int args(const struct px_func *f, const struct px_stmt *s, const struct px_opnd **a, int max)
{
    int i = s->op0, end = s->op0 + s->nop, n = 0;
    while (i < end && n < max) {
        a[n++] = &f->op[i];
        if (f->op[i].kind == PX_O_VEC || f->op[i].kind == PX_O_LIST)
            i += 1 + f->op[i].n;
        else
            i++;
    }
    return n;
}

static const struct px_func *find_func(struct pg_ctx *c, const char *n, const struct px_module **m)
{
    int mi, i;
    for (mi = 0; mi < c->nmod; mi++)
        for (i = 0; i < c->mod[mi]->nfn; i++)
            if (c->mod[mi]->fn[i].defined && !strcmp(c->mod[mi]->fn[i].name, n)) {
                *m = c->mod[mi];
                return &c->mod[mi]->fn[i];
            }
    return 0;
}

static void flat(struct pg_ctx *c, struct inst *I);

/* a call: the function's statements here */
static void call(struct pg_ctx *c, struct inst *I, const struct px_stmt *s)
{
    const struct px_opnd *a[8], *rets = 0, *fn, *argl = 0;
    int n = args(I->f, s, a, 8), k = 0, i;
    struct inst J;
    const struct px_module *cm = 0;
    const struct px_func *cf;
    if (n > k && a[k]->kind == PX_O_LIST)
        rets = a[k++];
    if (n <= k || a[k]->kind != PX_O_SYM)
        pg_fail(c, "%s: a call through a pointer", I->f->name);
    fn = a[k++];
    if (n > k && a[k]->kind == PX_O_LIST)
        argl = a[k++];
    if (s->guard)
        pg_fail(c, "%s: a guarded call", I->f->name);
    if (!strcmp(fn->sym, "vprintf")) {
        /* the driver's printf: a statement of its own, "vprintf" result, format, arguments (.param variables) */
        struct qst *t;
        int op0 = c->nq, si;
        if (!argl || argl->n != 2)
            pg_fail(c, "vprintf with other arguments");
        {
            struct qop *q = newq(c);
            q->kind = Q_SYM;
            q->sk = rets && rets->n ? lookup(c, I, rets[1].sym, &si) : SY_NONE;
            q->si = rets && rets->n ? si : -1;
        }
        for (i = 0; i < 2; i++) {
            struct qop *q;
            int sk = lookup(c, I, argl[1 + i].sym, &si);
            q = newq(c);
            q->kind = Q_SYM;
            q->sk = sk;
            q->si = si;
        }
        t = newst(c);
        t->kind = 1;
        t->op = "vprintf";
        t->op0 = op0;
        t->nop = 3;
        t->line = s->line;
        return;
    }
    cf = find_func(c, fn->sym, &cm);
    if (!cf)
        pg_fail(c, "%s calls %s, which is defined nowhere", I->f->name, fn->sym);
    {
        /* recursion: a function inlined in itself twice at most; deeper, the call traps (calls are not made yet) */
        const struct inst *a;
        int n = 0;
        for (a = I; a; a = a->parent)
            n += a->f == cf;
        if (n >= 2) {
            struct qst *t = newst(c);
            t->kind = 1;
            t->op = "trap";
            t->op0 = c->nq;
            t->nop = 0;
            t->line = s->line;
            /* (and on after it: the lanes that trap are gone) */
            t = newst(c);
            t->kind = 2;
            t->lab = c->nlab++;
            return;
        }
    }
    if (I->depth > 24)
        pg_fail(c, "%s: calls nested too deep (recursion is not done)", I->f->name);
    if ((rets ? rets->n : 0) != cf->nret || (argl ? argl->n : 0) != cf->npar)
        pg_fail(c, "%s: a call of %s with other parameters than it has", I->f->name, cf->name);
    memset(&J, 0, sizeof J);
    J.m = cm;
    J.f = cf;
    J.depth = I->depth + 1;
    J.parent = I;
    J.argpv = (int *)malloc((size_t)(cf->npar + 1) * sizeof(int));
    J.retpv = (int *)malloc((size_t)(cf->nret + 1) * sizeof(int));
    for (i = 0; i < cf->npar; i++) {
        int si, sk;
        if (argl[1 + i].kind != PX_O_SYM)
            pg_fail(c, "%s: an argument of a call that is not a .param variable", I->f->name);
        sk = lookup(c, I, argl[1 + i].sym, &si);
        if (sk != SY_PVAR)
            pg_fail(c, "%s: an argument of a call that is not a .param variable", I->f->name);
        J.argpv[i] = si;
    }
    for (i = 0; i < cf->nret; i++) {
        int si, sk;
        sk = rets[1 + i].kind == PX_O_SYM ? lookup(c, I, rets[1 + i].sym, &si) : -1;
        if (sk != SY_PVAR)
            pg_fail(c, "%s: a result of a call that is not a .param variable", I->f->name);
        J.retpv[i] = si;
    }
    J.cont = c->nlab++;
    flat(c, &J);
    {
        struct qst *t = newst(c);
        t->kind = 2;
        t->lab = J.cont;
    }
    free(J.argpv);
    free(J.retpv);
}

static void flat(struct pg_ctx *c, struct inst *I)
{
    const struct px_func *f = I->f;
    int i, j;
    I->rmap = (int *)malloc((size_t)(f->nreg + 1) * sizeof(int));
    for (i = 0; i < f->nreg; i++)
        I->rmap[i] = pg_newvreg(c, kind_of(f->reg[i].kind));
    I->lname = (const char **)malloc((size_t)(f->nst + 1) * sizeof(char *));
    I->lmap = (int *)malloc((size_t)(f->nst + 1) * sizeof(int));
    I->nl = 0;
    for (i = 0; i < f->nst; i++)
        if (f->st[i].kind == PX_S_LABEL) {
            I->lname[I->nl] = f->st[i].name;
            I->lmap[I->nl++] = c->nlab++;
        }
    j = 0;
    for (i = 0; i < f->nst; i++) {
        const struct px_stmt *s = &f->st[i];
        switch (s->kind) {
        case PX_S_LABEL: {
            struct qst *t = newst(c);
            int k;
            t->kind = 2;
            for (k = 0; k < I->nl; k++)
                if (I->lname[k] == s->name)
                    t->lab = I->lmap[k];
            break;
        }
        case PX_S_OPEN:
            I->scope = (int *)pg_grow(I->scope, I->nscope, &I->cscope, sizeof(int));
            I->scope[I->nscope++] = I->nnm;
            break;
        case PX_S_CLOSE:
            if (I->nscope)
                I->nnm = I->scope[--I->nscope];
            break;
        case PX_S_DECL:
            decl(c, I, s->name);
            break;
        case PX_S_INSN: {
            const struct px_opnd *a[16];
            int n, k, op0;
            struct qst *t;
            if (!strncmp(s->name, "call", 4)) {
                call(c, I, s);
                break;
            }
            if (!strcmp(s->name, "ret") && I->depth > 0) {
                /* the end of a called function: on after its call */
                struct qop *q;
                op0 = c->nq;
                q = newq(c);
                q->kind = Q_LAB;
                q->si = I->cont;
                t = newst(c);
                t->kind = 1;
                t->op = "bra";
                t->op0 = op0;
                t->nop = 1;
                if (s->guard) {
                    t->guard = I->rmap[s->greg];
                    t->gneg = s->guard < 0;
                }
                break;
            }
            n = args(f, s, a, 16);
            op0 = c->nq;
            for (k = 0; k < n; k++)
                topnd(c, I, a[k]);
            t = newst(c);
            t->kind = 1;
            t->op = s->name;
            t->op0 = op0;
            t->nop = n;
            t->line = s->line;
            if (s->guard) {
                t->guard = I->rmap[s->greg];
                t->gneg = s->guard < 0;
            }
            break;
        }
        }
        (void)j;
    }
    free(I->rmap);
    free(I->lname);
    free(I->lmap);
    free(I->nm);
    free(I->scope);
}

void pg_flatten(struct pg_ctx *c)
{
    struct inst I;
    int i;
    unsigned off = 0;
    collect_shared(c);
    memset(&I, 0, sizeof I);
    I.m = c->km;
    I.f = c->kf;
    I.depth = 0;
    /* the kernel's parameters: natural alignment, in order */
    c->nkp = c->kf->npar;
    c->koff = (unsigned *)malloc((size_t)(c->nkp + 1) * sizeof(unsigned));
    c->ksize = (unsigned *)malloc((size_t)(c->nkp + 1) * sizeof(unsigned));
    for (i = 0; i < c->kf->npar; i++) {
        const struct px_param *p = &c->kf->par[i];
        unsigned sz = tsize(p->type) * (unsigned)(p->count ? p->count : 1), al = p->align ? p->align : tsize(p->type);
        if (al > 16)
            al = 16;
        off = (off + al - 1) / al * al;
        c->koff[i] = off;
        c->ksize[i] = sz;
        off += sz;
    }
    c->kargs = off;
    c->maxntid = c->kf->reqntid[0] ? c->kf->reqntid[0] * (c->kf->reqntid[1] ? c->kf->reqntid[1] : 1) * (c->kf->reqntid[2] ? c->kf->reqntid[2] : 1)
               : c->kf->maxntid[0] ? c->kf->maxntid[0] * (c->kf->maxntid[1] ? c->kf->maxntid[1] : 1) * (c->kf->maxntid[2] ? c->kf->maxntid[2] : 1)
                                   : 0;
    flat(c, &I);
    /* where dynamic shared memory begins: after the static (16-aligned) */
    c->lds = (c->lds + 15) & ~15u;
    c->frame = (c->frame + 15) & ~15u;
}

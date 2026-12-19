/* px_parse.c - PTX text into a px_module (px.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#define PX_GETENV_ITSELF
#include "px.h"

/* Switches set for one compile by the superoptimiser (px_super.c), ahead of the environment: it tries the same
   kernel under several, under the run time's compile lock. val 0: unset whatever the environment says. */
#define PX_NOVR 32
static const char *ovr_name[PX_NOVR], *ovr_val[PX_NOVR];
static int novr;
int px_env_gen;

void px_env_set(const char *name, const char *val)
{
    int i;
    px_env_gen++;
    for (i = 0; i < novr; i++)
        if (!strcmp(ovr_name[i], name)) {
            ovr_val[i] = val;
            return;
        }
    if (novr < PX_NOVR)
        ovr_name[novr] = name, ovr_val[novr++] = val;
}

void px_env_clear(void)
{
    px_env_gen++;
    novr = 0;
}

const char *px_getenv(const char *name)
{
    static struct {
        const char *name, *val;
    } t[1024];
    unsigned long h = ((unsigned long)name >> 3) * 2654435761ul >> 7 & 1023;
    int n;
    for (n = 0; n < novr; n++)
        if (!strcmp(ovr_name[n], name))
            return ovr_val[n];
    for (n = 0; n < 1024 && t[h].name; n++, h = (h + 1) & 1023)
        if (t[h].name == name)
            return t[h].val;
    if (n == 1024)
        return getenv(name);
    t[h].val = getenv(name);
    t[h].name = name;
    return t[h].val;
}

struct blk {
    struct blk *next;
};

struct ps {
    const char *p, *end;
    int line;
    struct px_module *m;
    jmp_buf jb;
    char err[256];
    /* the function being read */
    struct px_stmt *st;
    int nst, capst;
    struct px_opnd *op;
    int nop, capop;
    struct px_reg *reg;
    int nreg, capreg;
    int *rh; /* registers by name: index + 1 */
    int rhn;
    /* the module's lists */
    int capfn, capvar;
};

static void fail(struct ps *s, const char *msg)
{
    sprintf(s->err, "line %d: %.200s", s->line, msg);
    longjmp(s->jb, 1);
}

static void *al(struct ps *s, size_t n)
{
    struct blk *b = (struct blk *)malloc(sizeof(struct blk) + 16 + n);
    if (!b)
        fail(s, "out of memory");
    b->next = (struct blk *)s->m->arena;
    s->m->arena = b;
    memset((char *)b + sizeof(struct blk) + (16 - sizeof(struct blk) % 16) % 16, 0, n);
    return (char *)b + sizeof(struct blk) + (16 - sizeof(struct blk) % 16) % 16;
}

/* strings are kept in chunks */
static char *sbuf;
static size_t sleft;
static const char *str(struct ps *s, const char *a, size_t n)
{
    char *r;
    if (n + 1 > sleft) {
        size_t c = n + 1 > 65536 ? n + 1 : 65536;
        sbuf = (char *)al(s, c);
        sleft = c;
    }
    r = sbuf;
    memcpy(r, a, n);
    r[n] = 0;
    sbuf += n + 1;
    sleft -= n + 1;
    return r;
}

static void *grow(struct ps *s, void *v, int *cap, int need, size_t sz)
{
    if (need <= *cap)
        return v;
    while (*cap < need)
        *cap = *cap ? 2 * *cap : 256;
    v = realloc(v, (size_t)*cap * sz);
    if (!v)
        fail(s, "out of memory");
    return v;
}

static void ws(struct ps *s)
{
    for (;;) {
        while (s->p < s->end && (*s->p == ' ' || *s->p == '\t' || *s->p == '\r' || *s->p == '\n')) {
            if (*s->p == '\n')
                s->line++;
            s->p++;
        }
        if (s->p + 1 < s->end && s->p[0] == '/' && s->p[1] == '/') {
            while (s->p < s->end && *s->p != '\n')
                s->p++;
            continue;
        }
        if (s->p + 1 < s->end && s->p[0] == '/' && s->p[1] == '*') {
            s->p += 2;
            while (s->p + 1 < s->end && !(s->p[0] == '*' && s->p[1] == '/')) {
                if (*s->p == '\n')
                    s->line++;
                s->p++;
            }
            s->p += 2;
            continue;
        }
        return;
    }
}

/* spaces and tabs only (a directive ends with its line) */
static void hws(struct ps *s)
{
    while (s->p < s->end && (*s->p == ' ' || *s->p == '\t' || *s->p == '\r'))
        s->p++;
}

static int idc(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$' || c == '.' || c == '%' || c == '@';
}

/* a name: letters, digits, _ $ . % @ */
static const char *word(struct ps *s, size_t *n)
{
    const char *a;
    ws(s);
    a = s->p;
    while (s->p < s->end && idc((unsigned char)*s->p))
        s->p++;
    *n = (size_t)(s->p - a);
    return a;
}

static int peek(struct ps *s)
{
    ws(s);
    return s->p < s->end ? (unsigned char)*s->p : 0;
}

static void expect(struct ps *s, int c)
{
    if (peek(s) != c) {
        char m[64];
        sprintf(m, "'%c' expected, found '%c'", c, s->p < s->end ? *s->p : '?');
        fail(s, m);
    }
    s->p++;
}

static int weq(const char *a, size_t n, const char *b)
{
    return strlen(b) == n && !memcmp(a, b, n);
}

static unsigned long num(struct ps *s)
{
    size_t n;
    const char *a = word(s, &n);
    char t[40];
    if (!n || n >= sizeof t)
        fail(s, "a number expected");
    memcpy(t, a, n);
    t[n] = 0;
    return strtoul(t, 0, 0);
}

/* ---- registers of the function ---- */

static unsigned hash(const char *a, size_t n)
{
    unsigned h = 2166136261u;
    while (n--)
        h = (h ^ (unsigned char)*a++) * 16777619u;
    return h;
}

static int reg_find(struct ps *s, const char *a, size_t n)
{
    unsigned h;
    if (!s->rhn)
        return -1;
    h = hash(a, n) & (unsigned)(s->rhn - 1);
    while (s->rh[h]) {
        const char *b = s->reg[s->rh[h] - 1].name;
        if (strlen(b) == n && !memcmp(a, b, n))
            return s->rh[h] - 1;
        h = (h + 1) & (unsigned)(s->rhn - 1);
    }
    return -1;
}

static void reg_ins(struct ps *s, int i)
{
    const char *b = s->reg[i].name;
    unsigned h = hash(b, strlen(b)) & (unsigned)(s->rhn - 1);
    /* (a name declared again takes the place of the earlier one: the later declaration is found) */
    while (s->rh[h] && strcmp(s->reg[s->rh[h] - 1].name, b))
        h = (h + 1) & (unsigned)(s->rhn - 1);
    s->rh[h] = i + 1;
}

static void reg_add(struct ps *s, const char *a, size_t n, int kind)
{
    int i;
    /* A name declared again - "{ .reg .b64 t; ... }" after "{ .reg .b32 t; ... }" - is another register:
       taken for the first, a t of 64 bits was one of 32, and what was moved into it went over the register
       behind it as well. Declared again with the same kind it stays the one (PX_REGONE: always). */
    i = reg_find(s, a, n);
    if (i >= 0 && (s->reg[i].kind == (unsigned char)kind || getenv("PX_REGONE")))
        return;
    s->reg = (struct px_reg *)grow(s, s->reg, &s->capreg, s->nreg + 1, sizeof *s->reg);
    s->reg[s->nreg].name = str(s, a, n);
    s->reg[s->nreg].kind = (unsigned char)kind;
    s->nreg++;
    if (4 * s->nreg > 3 * s->rhn) {
        free(s->rh);
        s->rhn = s->rhn ? 4 * s->rhn : 1024;
        s->rh = (int *)calloc((size_t)s->rhn, sizeof(int));
        if (!s->rh)
            fail(s, "out of memory");
        for (i = 0; i < s->nreg; i++)
            reg_ins(s, i);
    } else
        reg_ins(s, s->nreg - 1);
}

static int reg_kind(const char *t, size_t n)
{
    if (weq(t, n, ".pred"))
        return PX_R_PRED;
    if (weq(t, n, ".f32"))
        return PX_R_F32;
    if (weq(t, n, ".f64"))
        return PX_R_F64;
    if (weq(t, n, ".b64") || weq(t, n, ".u64") || weq(t, n, ".s64"))
        return PX_R_B64;
    if (weq(t, n, ".b32") || weq(t, n, ".u32") || weq(t, n, ".s32"))
        return PX_R_B32;
    if (weq(t, n, ".b16") || weq(t, n, ".u16") || weq(t, n, ".s16") || weq(t, n, ".f16"))
        return PX_R_B16;
    if (weq(t, n, ".b8") || weq(t, n, ".u8") || weq(t, n, ".s8"))
        return PX_R_B8;
    if (weq(t, n, ".b128"))
        return PX_R_B128;
    return PX_R_OTHER;
}

/* ".reg .b32 %r<6>, %x;" from after ".reg" */
static void reg_decl(struct ps *s)
{
    size_t n;
    const char *t = word(s, &n);
    int kind = reg_kind(t, n);
    for (;;) {
        const char *a = word(s, &n);
        if (!n)
            fail(s, "a register name expected");
        if (peek(s) == '<') {
            unsigned long c, i;
            char nm[80];
            s->p++;
            c = num(s);
            expect(s, '>');
            if (n > 40)
                fail(s, "a register name too long");
            for (i = 0; i < c; i++) {
                memcpy(nm, a, n);
                sprintf(nm + n, "%lu", i);
                reg_add(s, nm, strlen(nm), kind);
            }
        } else
            reg_add(s, a, n, kind);
        if (peek(s) == ',') {
            s->p++;
            continue;
        }
        break;
    }
    expect(s, ';');
}

/* ---- operands ---- */

static struct px_opnd *newop(struct ps *s)
{
    s->op = (struct px_opnd *)grow(s, s->op, &s->capop, s->nop + 1, sizeof *s->op);
    memset(&s->op[s->nop], 0, sizeof *s->op);
    s->op[s->nop].reg = -1;
    s->op[s->nop].reg2 = -1;
    return &s->op[s->nop++];
}

static int hexv(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* a number as written at a (n bytes, with its sign): the kind and the value */
static int numval(const char *a, size_t n, px_u64 *v, int *w)
{
    size_t i = 0;
    int neg = 0, base = 10;
    px_u64 x = 0;
    if (i < n && (a[i] == '-' || a[i] == '+'))
        neg = a[i++] == '-';
    if (n - i >= 2 && a[i] == '0' && (a[i + 1] == 'f' || a[i + 1] == 'F' || a[i + 1] == 'd' || a[i + 1] == 'D')) {
        *w = (a[i + 1] == 'f' || a[i + 1] == 'F') ? 4 : 8;
        for (i += 2; i < n; i++) {
            if (hexv((unsigned char)a[i]) < 0)
                return 0;
            x = x << 4 | (px_u64)hexv((unsigned char)a[i]);
        }
        *v = x;
        return PX_O_FIMM;
    }
    if (n - i >= 2 && a[i] == '0' && (a[i + 1] == 'x' || a[i + 1] == 'X'))
        base = 16, i += 2;
    else if (n - i >= 2 && a[i] == '0' && (a[i + 1] == 'b' || a[i + 1] == 'B'))
        base = 2, i += 2;
    else if (n - i >= 2 && a[i] == '0')
        base = 8, i++;
    if (i == n)
        return 0;
    for (; i < n; i++) {
        int d = hexv((unsigned char)a[i]);
        if (a[i] == 'U' && i + 1 == n)
            break;
        if (d < 0 || d >= base)
            return 0;
        x = x * (px_u64)base + (px_u64)d;
    }
    *v = neg ? (px_u64)0 - x : x;
    return PX_O_IMM;
}

/* "+ 8" / "-8" after a base, if there is one */
static void offset(struct ps *s, struct px_opnd *o)
{
    int c = peek(s);
    if (c == '+' || c == '-') {
        size_t n;
        const char *a;
        px_u64 v;
        int w, neg = c == '-', both = 0;
        s->p++;
        if (peek(s) == '-') { /* "+-8", as nvcc writes it */
            neg = !neg;
            both = 1;
            s->p++;
        }
        a = word(s, &n);
        if (numval(a, n, &v, &w) != PX_O_IMM)
            fail(s, "an offset expected");
        o->off = neg ? -(long)v : (long)v;
        o->hasoff = (unsigned char)(1 + both);
    }
}

static void opnd(struct ps *s);

static void opnds(struct ps *s, int close, int kind)
{
    int at = s->nop, n = 0;
    newop(s)->kind = (unsigned char)kind;
    s->p++;
    if (peek(s) != close)
        for (;;) {
            opnd(s);
            n++;
            if (peek(s) == ',') {
                s->p++;
                continue;
            }
            break;
        }
    expect(s, close);
    s->op[at].n = n;
}

static void opnd(struct ps *s)
{
    int c = peek(s);
    struct px_opnd *o;
    size_t n;
    const char *a;
    if (c == '{') {
        opnds(s, '}', PX_O_VEC);
        return;
    }
    if (c == '(') {
        opnds(s, ')', PX_O_LIST);
        return;
    }
    o = newop(s);
    if (c == '[') {
        s->p++;
        o->kind = PX_O_MEM;
        c = peek(s);
        a = word(s, &n);
        if (!n)
            fail(s, "an address expected");
        if (c == '%') {
            o->reg = reg_find(s, a, n);
            if (o->reg < 0)
                fail(s, "an address in an unknown register");
        } else
            o->sym = str(s, a, n);
        offset(s, o);
        /* ([tensor map, {coordinates}] of cp.async.bulk.tensor: the map as an address, the coordinates as a
           vector, the operand after it) */
        if (peek(s) == ',') {
            s->p++;
            if (peek(s) != '{')
                fail(s, "a vector expected after the address");
            else
                opnds(s, '}', PX_O_VEC);
        }
        expect(s, ']');
        return;
    }
    if (c == '!') {
        s->p++;
        o->neg = 1;
        c = peek(s);
    }
    if (c == '-' || c == '+' || (c >= '0' && c <= '9')) {
        int w = 0, k;
        a = s->p;
        if (c == '-' || c == '+')
            s->p++;
        (void)word(s, &n);
        n = (size_t)(s->p - a);
        k = numval(a, n, &o->v, &w);
        if (!k)
            fail(s, "a number not understood");
        o->kind = (unsigned char)k;
        o->w = (unsigned char)w;
        o->sym = str(s, a, n);
        return;
    }
    a = word(s, &n);
    if (!n)
        fail(s, "an operand expected");
    if (c == '%') {
        o->reg = reg_find(s, a, n);
        if (o->reg >= 0) {
            o->kind = PX_O_REG;
            if (peek(s) == '|') {
                s->p++;
                a = word(s, &n);
                o->reg2 = reg_find(s, a, n);
                if (o->reg2 < 0)
                    fail(s, "a pair's second register unknown");
            }
            return;
        }
        o->kind = PX_O_SREG;
        o->sym = str(s, a, n);
        return;
    }
    if (reg_find(s, a, n) >= 0) { /* (a register declared without '%') */
        o->reg = reg_find(s, a, n);
        o->kind = PX_O_REG;
        return;
    }
    if (o->neg)
        fail(s, "'!' before something that is not a register");
    o->kind = PX_O_SYM;
    o->sym = str(s, a, n);
    offset(s, o);
}

/* ---- a function's body ---- */

static struct px_stmt *newst(struct ps *s, int kind)
{
    s->st = (struct px_stmt *)grow(s, s->st, &s->capst, s->nst + 1, sizeof *s->st);
    memset(&s->st[s->nst], 0, sizeof *s->st);
    s->st[s->nst].kind = (unsigned char)kind;
    s->st[s->nst].line = s->line;
    s->st[s->nst].greg = -1;
    return &s->st[s->nst++];
}

/* the text from a to the next ';' outside a string, as one statement */
static void decl(struct ps *s, const char *a)
{
    int q = 0;
    while (s->p < s->end && (q || *s->p != ';')) {
        if (*s->p == '"')
            q = !q;
        if (*s->p == '\n')
            s->line++;
        s->p++;
    }
    if (s->p >= s->end)
        fail(s, "a declaration without its ';'");
    newst(s, PX_S_DECL)->name = str(s, a, (size_t)(s->p - a));
    s->p++;
}

static void body(struct ps *s)
{
    int depth = 0;
    expect(s, '{');
    newst(s, PX_S_OPEN);
    depth = 1;
    while (depth) {
        int c = peek(s), guard = 0, greg = -1;
        const char *a;
        size_t n;
        struct px_stmt *t;
        if (!c)
            fail(s, "a body without its '}'");
        if (c == '{') {
            s->p++;
            newst(s, PX_S_OPEN);
            depth++;
            continue;
        }
        if (c == '}') {
            s->p++;
            if (depth == 1) {
                /* a body that can run on into its '}' returns there, as ptxas has it (EXIT): without that ret, the
                   kernel ran past its last instruction (pxgen.py's cases, reduced by pxreduce, faulted with 715) */
                int k = s->nst - 1;
                const struct px_stmt *l;
                while (k >= 0 && s->st[k].kind == PX_S_DECL)
                    k--;
                l = k >= 0 ? &s->st[k] : 0;
                if (!l || l->kind != PX_S_INSN || l->guard ||
                    (strncmp(l->name, "ret", 3) && strncmp(l->name, "exit", 4) && strncmp(l->name, "trap", 4) &&
                     strncmp(l->name, "bra", 3))) {
                    struct px_stmt *r = newst(s, PX_S_INSN);
                    r->name = "ret";
                    r->op0 = s->nop;
                    r->nop = 0;
                }
            }
            newst(s, PX_S_CLOSE);
            depth--;
            continue;
        }
        if (c == '.') {
            a = s->p;
            (void)word(s, &n);
            if (weq(a, n, ".reg")) {
                const char *b = s->p;
                reg_decl(s);
                s->p = b;
            }
            decl(s, a);
            continue;
        }
        if (c == '@') {
            s->p++;
            guard = 1;
            if (peek(s) == '!') {
                guard = -1;
                s->p++;
            }
            a = word(s, &n);
            greg = reg_find(s, a, n);
            if (greg < 0)
                fail(s, "a guard that is not a register");
        }
        /* a label, or an opcode with its modifiers */
        ws(s);
        a = s->p;
        while (s->p < s->end && *s->p != ';' && *s->p != ' ' && *s->p != '\t' && *s->p != '\n' && *s->p != '\r') {
            if (*s->p == ':') {
                if (s->p + 1 < s->end && s->p[1] == ':') {
                    s->p += 2;
                    continue;
                }
                break;
            }
            s->p++;
        }
        n = (size_t)(s->p - a);
        if (!n)
            fail(s, "a statement expected");
        if (s->p < s->end && *s->p == ':') {
            if (guard)
                fail(s, "a guard before a label");
            s->p++;
            newst(s, PX_S_LABEL)->name = str(s, a, n);
            continue;
        }
        {
            int at = s->nst, op0 = s->nop;
            (void)newst(s, PX_S_INSN);
            if (peek(s) != ';')
                for (;;) {
                    opnd(s);
                    if (peek(s) == ',') {
                        s->p++;
                        continue;
                    }
                    break;
                }
            expect(s, ';');
            t = &s->st[at];
            t->name = str(s, a, n);
            t->guard = (signed char)guard;
            t->greg = greg;
            t->op0 = op0;
            t->nop = s->nop - op0;
        }
    }
}

/* ---- parameters ---- */

/* "(.param .u64 a, .param .align 8 .b8 b[16])": the list, *np its length */
static struct px_param *params(struct ps *s, int *np)
{
    struct px_param tmp[512], *r;
    int n = 0;
    expect(s, '(');
    if (peek(s) != ')')
        for (;;) {
            struct px_param *q;
            size_t k;
            const char *a;
            if (n == 512)
                fail(s, "too many parameters");
            q = &tmp[n++];
            memset(q, 0, sizeof *q);
            a = word(s, &k);
            if (!weq(a, k, ".param") && !weq(a, k, ".reg"))
                fail(s, "'.param' expected");
            for (;;) {
                a = word(s, &k);
                if (!k)
                    fail(s, "a parameter's name expected");
                if (weq(a, k, ".align")) {
                    unsigned long v = num(s);
                    if (!q->type)
                        q->align = (unsigned)v;
                    continue;
                }
                if (a[0] == '.') {
                    if (!q->type)
                        q->type = str(s, a, k);
                    continue; /* (.ptr, a space: kept out) */
                }
                q->name = str(s, a, k);
                break;
            }
            if (!q->type)
                fail(s, "a parameter without a type");
            while (peek(s) == '[') {
                unsigned long v;
                s->p++;
                v = peek(s) == ']' ? 0 : num(s);
                expect(s, ']');
                q->count = q->count ? q->count * v : v;
            }
            if (peek(s) == ',') {
                s->p++;
                continue;
            }
            break;
        }
    expect(s, ')');
    *np = n;
    if (!n)
        return 0;
    r = (struct px_param *)al(s, (size_t)n * sizeof *r);
    memcpy(r, tmp, (size_t)n * sizeof *r);
    return r;
}

static void three(struct ps *s, unsigned *v)
{
    int i;
    v[0] = v[1] = v[2] = 1;
    for (i = 0; i < 3; i++) {
        v[i] = (unsigned)num(s);
        hws(s);
        if (s->p < s->end && *s->p == ',')
            s->p++;
        else
            break;
    }
}

static void func(struct ps *s, int entry, int visible, int weak, int ext)
{
    struct px_module *m = s->m;
    struct px_func *f;
    size_t n;
    const char *a;
    char attrs[1024];
    size_t na = 0;
    m->fn = (struct px_func *)grow(s, m->fn, &s->capfn, m->nfn + 1, sizeof *m->fn);
    f = &m->fn[m->nfn];
    memset(f, 0, sizeof *f);
    f->entry = (unsigned char)entry;
    f->visible = (unsigned char)visible;
    f->weak = (unsigned char)weak;
    f->ext = (unsigned char)ext;
    if (peek(s) == '(')
        f->ret = params(s, &f->nret);
    a = word(s, &n);
    if (!n)
        fail(s, "a function's name expected");
    f->name = str(s, a, n);
    if (peek(s) == '(')
        f->par = params(s, &f->npar);
    for (;;) {
        int c = peek(s);
        if (c == ';') {
            s->p++;
            break;
        }
        if (c == '{') {
            s->nst = s->nop = s->nreg = 0;
            if (s->rhn)
                memset(s->rh, 0, (size_t)s->rhn * sizeof(int));
            body(s);
            f->defined = 1;
            f->nst = s->nst;
            f->nop = s->nop;
            f->nreg = s->nreg;
            f->st = (struct px_stmt *)al(s, (size_t)(s->nst + 1) * sizeof *f->st);
            memcpy(f->st, s->st, (size_t)s->nst * sizeof *f->st);
            f->op = (struct px_opnd *)al(s, (size_t)(s->nop + 1) * sizeof *f->op);
            memcpy(f->op, s->op, (size_t)s->nop * sizeof *f->op);
            f->reg = (struct px_reg *)al(s, (size_t)(s->nreg + 1) * sizeof *f->reg);
            memcpy(f->reg, s->reg, (size_t)s->nreg * sizeof *f->reg);
            break;
        }
        if (c != '.')
            fail(s, "a function's body or ';' expected");
        a = word(s, &n);
        if (weq(a, n, ".maxntid"))
            three(s, f->maxntid);
        else if (weq(a, n, ".reqntid"))
            three(s, f->reqntid);
        else if (weq(a, n, ".minnctapersm"))
            f->minnctapersm = (unsigned)num(s);
        else if (weq(a, n, ".maxnreg"))
            f->maxnreg = (unsigned)num(s);
        else {
            /* kept as text, to the end of its line */
            const char *e;
            hws(s);
            e = s->p;
            while (e < s->end && *e != '\n' && *e != '{' && *e != ';')
                e++;
            if (na + (size_t)(e - a) + 2 < sizeof attrs) {
                memcpy(attrs + na, a, (size_t)(e - a));
                na += (size_t)(e - a);
                attrs[na++] = '\n';
            }
            s->p = e;
        }
    }
    if (na)
        f->attrs = str(s, attrs, na);
    m->nfn++;
}

/* a variable, from its first word at a (the linkage words and the space already read up to s->p) */
static void var(struct ps *s, const char *a, const char *space, size_t nspace)
{
    struct px_module *m = s->m;
    struct px_var *v;
    const char *name = 0, *type = 0;
    size_t nname = 0, ntype = 0, n;
    unsigned long count = 0;
    unsigned align = 0;
    int hasinit = 0;
    for (;;) {
        int c = peek(s);
        const char *w;
        if (c == ';' || c == '=' || !c)
            break;
        if (c == '[') {
            unsigned long k;
            s->p++;
            k = peek(s) == ']' ? 0 : num(s);
            expect(s, ']');
            count = count ? count * k : k;
            continue;
        }
        w = word(s, &n);
        if (!n)
            fail(s, "a variable's declaration not understood");
        if (weq(w, n, ".align"))
            align = (unsigned)num(s);
        else if (w[0] == '.') {
            if (!type)
                type = w, ntype = n;
        } else
            name = w, nname = n;
    }
    if (peek(s) == '=') {
        hasinit = 1;
        while (s->p < s->end && *s->p != ';') {
            if (*s->p == '\n')
                s->line++;
            s->p++;
        }
    }
    expect(s, ';');
    if (!name || !type)
        fail(s, "a variable without a name or a type");
    m->var = (struct px_var *)grow(s, m->var, &s->capvar, m->nvar + 1, sizeof *m->var);
    v = &m->var[m->nvar++];
    memset(v, 0, sizeof *v);
    v->text = str(s, a, (size_t)(s->p - 1 - a));
    v->name = str(s, name, nname);
    v->type = str(s, type, ntype);
    v->space = str(s, space, nspace);
    v->align = align;
    v->count = count;
    v->hasinit = (unsigned char)hasinit;
}

static void module(struct ps *s)
{
    for (;;) {
        int c = peek(s), visible = 0, weak = 0, ext = 0;
        const char *a, *first;
        size_t n;
        if (!c)
            return;
        if (c != '.')
            fail(s, "a directive expected");
        first = a = word(s, &n);
        if (weq(a, n, ".version")) {
            a = word(s, &n);
            s->m->version = str(s, a, n);
            continue;
        }
        if (weq(a, n, ".target")) {
            const char *e;
            hws(s);
            a = e = s->p;
            while (e < s->end && *e != '\n')
                e++;
            s->p = e;
            while (e > a && (e[-1] == ' ' || e[-1] == '\r' || e[-1] == '\t'))
                e--;
            s->m->target = str(s, a, (size_t)(e - a));
            continue;
        }
        if (weq(a, n, ".address_size")) {
            s->m->address_size = (int)num(s);
            continue;
        }
        if (weq(a, n, ".file") || weq(a, n, ".loc")) {
            while (s->p < s->end && *s->p != '\n')
                s->p++;
            continue;
        }
        if (weq(a, n, ".section")) { /* debug sections: left out */
            while (s->p < s->end && *s->p != '{' && *s->p != '\n')
                s->p++;
            if (peek(s) == '{') {
                while (s->p < s->end && *s->p != '}') {
                    if (*s->p == '\n')
                        s->line++;
                    s->p++;
                }
                expect(s, '}');
            }
            continue;
        }
        /* linkage words, then .func / .entry or a variable's space */
        for (;;) {
            if (weq(a, n, ".visible"))
                visible = 1;
            else if (weq(a, n, ".weak"))
                weak = 1;
            else if (weq(a, n, ".extern"))
                ext = 1;
            else if (!weq(a, n, ".common"))
                break;
            a = word(s, &n);
        }
        if (weq(a, n, ".func") || weq(a, n, ".entry")) {
            func(s, weq(a, n, ".entry"), visible, weak, ext);
            continue;
        }
        if (weq(a, n, ".global") || weq(a, n, ".shared") || weq(a, n, ".const") || weq(a, n, ".tex")) {
            var(s, first, first, (size_t)(a + n - first));
            continue;
        }
        fail(s, "a directive this does not know");
    }
}

struct px_module *px_parse(const char *text, size_t n, const char **err)
{
    static char errbuf[256];
    struct ps s;
    struct px_module *volatile m = (struct px_module *)calloc(1, sizeof(struct px_module));
    memset(&s, 0, sizeof s);
    if (!m) {
        *err = "out of memory";
        return 0;
    }
    s.p = text;
    s.end = text + n;
    s.line = 1;
    s.m = m;
    sbuf = 0;
    sleft = 0;
    if (setjmp(s.jb)) {
        strcpy(errbuf, s.err);
        *err = errbuf;
        free(s.st);
        free(s.op);
        free(s.reg);
        free(s.rh);
        px_free(m);
        return 0;
    }
    module(&s);
    free(s.st);
    free(s.op);
    free(s.reg);
    free(s.rh);
    return m;
}

void px_free(struct px_module *m)
{
    struct blk *b, *nx;
    if (!m)
        return;
    for (b = (struct blk *)m->arena; b; b = nx) {
        nx = b->next;
        free(b);
    }
    free(m->fn);
    free(m->var);
    free(m);
}

/* ---- printing ---- */

static int pr_op(const struct px_func *f, int i, char *b, int *used)
{
    const struct px_opnd *o = &f->op[i];
    int n = 0, k, j;
    *used = 1;
    switch (o->kind) {
    case PX_O_REG:
        n += sprintf(b + n, "%s%s", o->neg ? "!" : "", f->reg[o->reg].name);
        if (o->reg2 >= 0)
            n += sprintf(b + n, "|%s", f->reg[o->reg2].name);
        break;
    case PX_O_IMM:
    case PX_O_FIMM:
    case PX_O_SREG:
        n += sprintf(b + n, "%s", o->sym);
        break;
    case PX_O_SYM:
        n += sprintf(b + n, "%s", o->sym);
        if (o->hasoff)
            n += sprintf(b + n, o->hasoff == 2 ? "+%ld" : o->off < 0 ? "%ld" : "+%ld", o->off);
        break;
    case PX_O_MEM:
        n += sprintf(b + n, "[%s", o->reg >= 0 ? f->reg[o->reg].name : o->sym);
        if (o->hasoff)
            n += sprintf(b + n, o->hasoff == 2 ? "+%ld" : o->off < 0 ? "%ld" : "+%ld", o->off);
        n += sprintf(b + n, "]");
        break;
    case PX_O_VEC:
    case PX_O_LIST:
        b[n++] = o->kind == PX_O_VEC ? '{' : '(';
        for (k = 0, j = i + 1; k < o->n; k++) {
            int u;
            if (k)
                n += sprintf(b + n, ", ");
            n += pr_op(f, j, b + n, &u);
            j += u;
        }
        b[n++] = o->kind == PX_O_VEC ? '}' : ')';
        b[n] = 0;
        *used = j - i;
        break;
    default:
        break;
    }
    return n;
}

int px_print(const struct px_func *f, const struct px_stmt *s, char *b)
{
    int n = 0, i, first = 1;
    switch (s->kind) {
    case PX_S_LABEL:
        return sprintf(b, "%s:", s->name);
    case PX_S_OPEN:
        return sprintf(b, "{");
    case PX_S_CLOSE:
        return sprintf(b, "}");
    case PX_S_DECL:
        return sprintf(b, "%.4000s;", s->name);
    default:
        break;
    }
    if (s->guard)
        n += sprintf(b + n, "@%s%s ", s->guard < 0 ? "!" : "", f->reg[s->greg].name);
    n += sprintf(b + n, "%s", s->name);
    for (i = s->op0; i < s->op0 + s->nop;) {
        int u;
        n += sprintf(b + n, first ? " " : ", ");
        first = 0;
        n += pr_op(f, i, b + n, &u);
        i += u;
        if (n > PX_MAXLINE - 600)
            break;
    }
    n += sprintf(b + n, ";");
    return n;
}

/* Pairs of 32-bit shared-memory accesses made one of 64 bits (px_pairmem). mcc writes a float2 kept in shared memory
   as two words, "ld.shared.u32 %r, [a]; ld.shared.f32 %f, [a+4]" (and the same for the stores), where ptxas makes one
   LDS.64: recon's FFT column pass had 54 LDS for ptxas's 27 LDS.64. Two such statements, one right after the other, of
   the same base and offsets o and o + 4, become "ld.shared.v2.b32 {%r, %f}, [a]" ("st.shared.v2.b32 [a], {x, y}"), the
   second a place only, where the address is known to be a multiple of 8: o is, and the base register is by its
   writes - the shared variable's .align, shifts, sums, products, masks of what is so, followed back through the
   function (every write of the register, at most 8 deep; anything else counts as a multiple of 1). PX_NOPAIRMEM. */
static unsigned pm_low(px_u64 v) { unsigned a = 1; if (!v) return 16; while (!(v & 1) && a < 16) v >>= 1, a <<= 1; return a; }
static unsigned pm_align(const struct px_module *m, const struct px_func *f, int reg, int depth, unsigned char *busy);
static unsigned pm_opal(const struct px_module *m, const struct px_func *f, const struct px_opnd *o, int depth, unsigned char *busy)
{
    int i;
    if (o->kind == PX_O_IMM)
        return pm_low(o->v);
    if (o->kind == PX_O_REG && o->reg2 < 0)
        return pm_align(m, f, o->reg, depth + 1, busy);
    if (o->kind == PX_O_SYM && o->sym)
        for (i = 0; i < m->nvar; i++)
            if (m->var[i].name && !strcmp(m->var[i].name, o->sym) && m->var[i].space && strstr(m->var[i].space, ".shared")) {
                unsigned a = m->var[i].align ? m->var[i].align : 1, b = pm_low((px_u64)o->off);
                return a < b ? a : b;
            }
    return 1;
}
static unsigned pm_min(unsigned a, unsigned b) { return a < b ? a : b; }
static unsigned pm_def(const struct px_module *m, const struct px_func *f, const struct px_stmt *s, int depth, unsigned char *busy)
{
    const struct px_opnd *o = &f->op[s->op0];
    const char *n = s->name;
    unsigned a, b;
    if (s->guard || s->nop < 2)
        return 1;
    if (!strncmp(n, "mov.", 4) && s->nop == 2 && (strstr(n, "32") || strstr(n, "64")))
        return pm_opal(m, f, &o[1], depth, busy);
    if ((!strncmp(n, "cvt.u", 5) || !strncmp(n, "cvt.s", 5)) && !strchr(n + 4, 'f') && s->nop == 2)
        return pm_opal(m, f, &o[1], depth, busy);
    if ((!strncmp(n, "cvta.shared", 11) || !strncmp(n, "cvta.to.shared", 14)) && s->nop == 2)
        return pm_opal(m, f, &o[1], depth, busy);
    if (s->nop != 3 && !(s->nop == 4 && !strncmp(n, "mad.", 4)))
        return 1;
    if (!strncmp(n, "shl.b", 5) && o[2].kind == PX_O_IMM)
        return o[2].v >= 4 ? 16 : pm_min(16, pm_opal(m, f, &o[1], depth, busy) << o[2].v);
    if (!strncmp(n, "add.s", 5) || !strncmp(n, "add.u", 5) || !strncmp(n, "sub.s", 5) || !strncmp(n, "sub.u", 5))
        return pm_min(pm_opal(m, f, &o[1], depth, busy), pm_opal(m, f, &o[2], depth, busy));
    if (!strncmp(n, "mul.lo.", 7) || !strncmp(n, "mul.wide.", 9) || !strncmp(n, "mad.lo.", 7) || !strncmp(n, "mad.wide.", 9)) {
        a = pm_min(16, pm_opal(m, f, &o[1], depth, busy) * pm_opal(m, f, &o[2], depth, busy));
        return s->nop == 4 ? pm_min(a, pm_opal(m, f, &o[3], depth, busy)) : a;
    }
    if (!strncmp(n, "and.b", 5)) {
        a = pm_opal(m, f, &o[1], depth, busy), b = pm_opal(m, f, &o[2], depth, busy);
        return a > b ? a : b;
    }
    return 1;
}
static unsigned pm_align(const struct px_module *m, const struct px_func *f, int reg, int depth, unsigned char *busy)
{
    unsigned a = 16;
    int i, k, nd = 0;
    if (depth > 8 || busy[reg])
        return 1;
    busy[reg] = 1;
    for (i = 0; i < f->nst && a > 1; i++) {
        const struct px_stmt *s = &f->st[i];
        const struct px_opnd *o;
        if (s->kind != PX_S_INSN || s->nop < 1)
            continue;
        o = &f->op[s->op0];
        if (o->kind == PX_O_REG && o->reg == reg && strncmp(s->name, "st.", 3) && strncmp(s->name, "red.", 4))
            nd++, a = pm_min(a, pm_def(m, f, s, depth, busy));
        else if (o->kind == PX_O_REG && o->reg2 == reg)
            a = 1;
        else if (o->kind == PX_O_VEC || o->kind == PX_O_LIST)
            for (k = 1; k <= o->n && s->op0 + k < f->nop; k++)
                if (o[k].kind == PX_O_REG && o[k].reg == reg)
                    a = 1;
    }
    busy[reg] = 0;
    return nd ? a : 1;
}
static int pm_w32(const char *n, int ld)
{
    static const char *const t[] = {"u32", "s32", "b32", "f32", 0};
    int i;
    const char *p = ld ? "ld.shared." : "st.shared.";
    if (strncmp(n, p, 10))
        return 0;
    for (i = 0; t[i]; i++)
        if (!strcmp(n + 10, t[i]))
            return 1;
    return 0;
}
int px_pairmem(struct px_module *m)
{
    int fi, i, np = 0;
    if (getenv("PX_NOPAIRMEM"))
        return 0;
    for (fi = 0; fi < m->nfn; fi++) {
        struct px_func *f = &m->fn[fi];
        unsigned char *busy = f->nreg > 0 ? (unsigned char *)calloc((size_t)f->nreg, 1) : 0;
        if (!busy)
            continue;
        for (i = 0; i + 1 < f->nst; i++) {
            struct px_stmt *s = &f->st[i], *t = &f->st[i + 1];
            struct px_opnd *o = &f->op[s->op0], *q, x0, x1, mm;
            int ld;
            if (s->kind != PX_S_INSN || t->kind != PX_S_INSN || s->guard || t->guard || s->nop != 2 || t->nop != 2 ||
                t->op0 != s->op0 + 2)
                continue;
            ld = pm_w32(s->name, 1) && pm_w32(t->name, 1);
            if (!ld && !(pm_w32(s->name, 0) && pm_w32(t->name, 0)))
                continue;
            q = &f->op[t->op0];
            {
                struct px_opnd *a = ld ? &o[1] : &o[0], *b = ld ? &q[1] : &q[0], *v0 = ld ? &o[0] : &o[1], *v1 = ld ? &q[0] : &q[1];
                if (a->kind != PX_O_MEM || b->kind != PX_O_MEM || a->reg != b->reg || b->off != a->off + 4 || (a->off & 7) ||
                    (a->reg < 0 && (!a->sym || !b->sym || strcmp(a->sym, b->sym))) || v0->kind != PX_O_REG || v1->kind != PX_O_REG ||
                    v0->reg2 >= 0 || v1->reg2 >= 0)
                    continue;
                if (ld && (v0->reg == v1->reg || v0->reg == a->reg))
                    continue;
                memset(&mm, 0, sizeof mm);
                mm.kind = PX_O_SYM, mm.reg = mm.reg2 = -1, mm.sym = a->sym;
                if (a->reg >= 0 ? pm_align(m, f, a->reg, 0, busy) < 8 : pm_opal(m, f, &mm, 0, busy) < 8)
                    continue;
                x0 = *v0, x1 = *v1, mm = *a;
            }
            memset(&o[ld ? 0 : 1], 0, sizeof *o);
            o[ld ? 0 : 1].kind = PX_O_VEC, o[ld ? 0 : 1].n = 2, o[ld ? 0 : 1].reg = o[ld ? 0 : 1].reg2 = -1;
            if (ld)
                o[1] = x0, o[2] = x1, o[3] = mm;
            else
                o[0] = mm, o[2] = x0, o[3] = x1;
            s->name = ld ? "ld.shared.v2.b32" : "st.shared.v2.b32";
            s->nop = 4;
            t->kind = PX_S_DECL, t->name = "", t->nop = 0;
            np++, i++;
        }
        free(busy);
    }
    return np;
}

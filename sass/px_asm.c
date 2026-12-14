/* px_asm.c - one instruction of sm_120 assembler text into a sass_insn: the inverse of sass_print (sass.c).
 *
 * The classes' text templates (sasstab.c, from sm120.def) are run backwards against the text: literal
 * characters must stand there, a field is read where the template prints one, and a condition "{f?...}" is
 * tried both ways. The first class whose template takes the whole text, and whose encoding decodes again to
 * the same class and fields, is the instruction. Fields that the text does not show are 0.
 *
 * Beyond what nvdisasm writes, a floating constant may be given as its bits ("0x3f800000"), a signed
 * constant as the unsigned number of the field's width ("0xfffffffd"), and a negative memory offset as
 * "-0x10" (nvdisasm: "+-0x10").
 *
 * The scheduling fields are set to what holds anywhere (docs/sass-sm120.md, section 4: no stall count,
 * yield, no barriers, no reuse: the instruction waits for everything before it), unless ".reuse" is written. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sass.h"
#include "px_asm.h"

/* a condition of the template, taken one way while its field was not known yet */
struct chk {
    unsigned char idx, pow2, have_eq, want;
    sass_u64 eq;
};
#define MAXCHK 48

struct st {
    const struct sass_class *c;
    sass_u64 f[SASS_MAXF];
    unsigned char known[SASS_MAXF];
    struct chk chk[MAXCHK];
    int nchk;
    unsigned ex;
    sass_u64 pc;
    int steps;
};

struct seg {
    const char *s, *end;
    const struct seg *next;
};

static int fits(const struct sass_field *f, sass_u64 v)
{
    return f->width >= 64 || (v >> f->width) == 0;
}

static int rel(const struct chk *c, sass_u64 v)
{
    return c->pow2 ? (v != 0 && (v & (v - 1)) == 0) : c->have_eq ? v == c->eq : v != 0;
}

/* v for field idx agrees with every condition taken on it so far */
static int chk_ok(const struct st *s, int idx, sass_u64 v)
{
    int i;
    for (i = 0; i < s->nchk; i++)
        if (s->chk[i].idx == idx && rel(&s->chk[i], v) != s->chk[i].want)
            return 0;
    return 1;
}

static int hexd(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* "0x<hex>" at t: the value, and the length (0: not there) */
static int rd_hex(const char *t, sass_u64 *v)
{
    int n = 2;
    sass_u64 x = 0;
    if (t[0] != '0' || (t[1] != 'x' && t[1] != 'X') || hexd((unsigned char)t[2]) < 0)
        return 0;
    while (hexd((unsigned char)t[n]) >= 0)
        x = x << 4 | (sass_u64)hexd((unsigned char)t[n++]);
    *v = x;
    return n;
}

static int rd_dec(const char *t, sass_u64 *v)
{
    int n = 0;
    sass_u64 x = 0;
    while (t[n] >= '0' && t[n] <= '9')
        x = x * 10 + (sass_u64)(t[n++] - '0');
    *v = x;
    return n;
}

static sass_u64 f64bits(double d)
{
    sass_u64 v;
    memcpy(&v, &d, 8);
    return v;
}

static unsigned f32bits(double d)
{
    float f = (float)d;
    unsigned v;
    memcpy(&v, &f, 4);
    return v;
}

/* a double that is exactly a half: its bits */
static unsigned halfbits(double d)
{
    sass_u64 b = f64bits(d);
    unsigned sign = (unsigned)(b >> 63), m;
    int e = (int)((b >> 52) & 0x7ff) - 1023;
    sass_u64 frac = b & (((sass_u64)1 << 52) - 1);
    if (d == 0)
        return sign << 15;
    if (e >= -14)
        return sign << 15 | (unsigned)(e + 15) << 10 | (unsigned)(frac >> 42);
    /* subnormal: 0.m * 2^-14 */
    m = (unsigned)(((frac | ((sass_u64)1 << 52)) >> 42) >> (-14 - e));
    return sign << 15 | m;
}

/* a floating constant as nvdisasm writes it (or as plain hex bits): the field's value */
static int rd_fp(const char *t, int kind, sass_u64 *v)
{
    char *e;
    double d;
    int n;
    static const sass_u64 inf[4] = {0x7f800000UL, 0x7ff00000UL, 0x7f80UL, 0x7c00UL};
    int k = kind == SASS_K_F32 ? 0 : kind == SASS_K_F64HI ? 1 : kind == SASS_K_BF16 ? 2 : 3;
    int top = k == 0 ? 31 : k == 1 ? 31 : 15;
    if ((n = rd_hex(t, v)) != 0)
        return n;
    /* (+INF, -INF, +QNAN, -QNAN, at a line's end or with the space nvdisasm leaves before a comma; a NaN is
       the quiet one with no other bits) */
    if ((t[0] == '+' || t[0] == '-') && (!strncmp(t + 1, "INF", 3) || !strncmp(t + 1, "QNAN", 4))) {
        static const sass_u64 qn[4] = {0x00400000UL, 0x00080000UL, 0x0040UL, 0x0200UL};
        int nan = t[1] == 'Q', len = nan ? 5 : 4;
        if (!((t[len] >= 'A' && t[len] <= 'Z') || (t[len] >= '0' && t[len] <= '9'))) {
            *v = inf[k] | (nan ? qn[k] : 0) | (t[0] == '-' ? (sass_u64)1 << top : 0);
            return len + (t[len] == ' ');
        }
    }
    if (!strncmp(t, "-0.0 ", 5)) {
        *v = (sass_u64)1 << top;
        return 5;
    }
    if (!((t[0] >= '0' && t[0] <= '9') || ((t[0] == '-' || t[0] == '.') && ((t[1] >= '0' && t[1] <= '9') || t[1] == '.'))))
        return 0;
    d = strtod(t, &e);
    if (e == t)
        return 0;
    *v = k == 0 ? f32bits(d) : k == 1 ? f64bits(d) >> 32 : k == 2 ? f32bits(d) >> 16 : halfbits(d);
    return (int)(e - t);
}

static int go(struct st *s, const struct seg *q, const char *t);
/* (set where a field relative to the instruction's address was read: what px_asm0 made then depends on pc - px_asm's
   cache keeps the others for any address) */
static int px_asm_relseen;

/* field idx takes value v (checked against what is known of it), and matching goes on */
static int with(struct st *s, int idx, sass_u64 v, const struct seg *q, const char *t)
{
    int r;
    unsigned char k0 = s->known[idx];
    sass_u64 v0 = s->f[idx];
    if (!fits(&s->c->f[idx], v))
        return 0;
    if (k0)
        return v0 == v ? go(s, q, t) : 0;
    if (!chk_ok(s, idx, v))
        return 0;
    s->known[idx] = 1;
    s->f[idx] = v;
    r = go(s, q, t);
    if (!r) {
        s->known[idx] = 0;
        s->f[idx] = v0;
    }
    return r;
}

/* the template's field idx is printed at t: every way of reading it there */
static int field(struct st *s, int idx, int raw, const struct seg *q, const char *t)
{
    const struct sass_field *f = &s->c->f[idx];
    unsigned w = f->width;
    sass_u64 v, ones = w >= 64 ? ~(sass_u64)0 : ((sass_u64)1 << w) - 1;
    int n, kind = f->kind;
    if (raw == 'x') {
        if (!(n = rd_hex(t, &v)))
            return 0;
        if (kind == SASS_K_UMEMOFF) {
            if (v & (((sass_u64)1 << f->arg) - 1))
                return 0;
            v >>= f->arg;
        }
        return with(s, idx, v, q, t + n);
    }
    if (raw == 's') {
        int neg = t[0] == '-';
        if (!(n = rd_hex(t + neg, &v)))
            return 0;
        return with(s, idx, neg ? (ones + 1 - v) & ones : v, q, t + neg + n);
    }
    if (raw == 'b' || raw == 'h')
        kind = raw == 'b' ? SASS_K_BF16 : SASS_K_F16;
    switch (kind) {
    case SASS_K_REG:
        if (t[0] == 'R' && t[1] == 'Z')
            return with(s, idx, 255, q, t + 2);
        if (t[0] == 'R' && (n = rd_dec(t + 1, &v)) != 0)
            return with(s, idx, v, q, t + 1 + n);
        return 0;
    case SASS_K_UREG:
        if (!strncmp(t, "URZ", 3))
            return with(s, idx, ones, q, t + 3);
        if (t[0] == 'U' && t[1] == 'R' && (n = rd_dec(t + 2, &v)) != 0)
            return with(s, idx, v, q, t + 2 + n);
        return 0;
    case SASS_K_PRED:
        if (t[0] == 'P' && t[1] == 'T')
            return with(s, idx, 7, q, t + 2);
        if (t[0] == 'P' && (n = rd_dec(t + 1, &v)) != 0)
            return with(s, idx, v, q, t + 1 + n);
        return 0;
    case SASS_K_UPRED:
        if (!strncmp(t, "UPT", 3))
            return with(s, idx, 7, q, t + 3);
        if (t[0] == 'U' && t[1] == 'P' && (n = rd_dec(t + 2, &v)) != 0)
            return with(s, idx, v, q, t + 2 + n);
        return 0;
    case SASS_K_BREG:
        if (t[0] == 'B' && (n = rd_dec(t + 1, &v)) != 0)
            return with(s, idx, v, q, t + 1 + n);
        return 0;
    case SASS_K_HEX:
        if (!(n = rd_hex(t, &v)))
            return 0;
        return with(s, idx, v, q, t + n);
    case SASS_K_SCALED:
        if (!(n = rd_hex(t, &v)) || (v & (((sass_u64)1 << f->arg) - 1)))
            return 0;
        return with(s, idx, v >> f->arg, q, t + n);
    case SASS_K_DEC:
        if (!(n = rd_dec(t, &v)))
            return 0;
        return with(s, idx, v, q, t + n);
    case SASS_K_SHEX: {
        int neg = t[0] == '-';
        if (!(n = rd_hex(t + neg, &v)) || (v & (((sass_u64)1 << f->arg) - 1)))
            return 0;
        v >>= f->arg;
        if (neg)
            v = (ones + 1 - v) & ones;
        return with(s, idx, v, q, t + neg + n);
    }
    case SASS_K_MEMOFF:
    case SASS_K_UMEMOFF: {
        int neg = 0, k = 0;
        if (t[0] == '+' && t[1] == '-' && kind == SASS_K_MEMOFF)
            neg = 1, k = 2;
        else if (t[0] == '+')
            k = 1;
        else if (t[0] == '-' && kind == SASS_K_MEMOFF)
            neg = 1, k = 1;
        else
            return with(s, idx, 0, q, t); /* (nothing is written for 0) */
        if (!(n = rd_hex(t + k, &v)) || (v & (((sass_u64)1 << f->arg) - 1)))
            return 0;
        v >>= f->arg;
        if (neg)
            v = (ones + 1 - v) & ones;
        if (v == 0)
            return 0;
        return with(s, idx, v, q, t + k + n);
    }
    case SASS_K_REL: {
        int neg = t[0] == '-';
        sass_u64 d;
        px_asm_relseen = 1;
        if (!(n = rd_hex(t + neg, &v)))
            return 0;
        if (neg)
            v = (sass_u64)0 - v;
        d = v - s->pc - 16;
        if (d & (((sass_u64)1 << f->arg) - 1))
            return 0;
        d = (sass_u64)((long)d >> f->arg) & ones;
        return with(s, idx, d, q, t + neg + n);
    }
    case SASS_K_F32:
    case SASS_K_F64HI:
    case SASS_K_BF16:
    case SASS_K_F16:
        if (!(n = rd_fp(t, kind, &v)))
            return 0;
        return with(s, idx, v, q, t + n);
    case SASS_K_ENUM: {
        const struct sass_enum *e = &sass_enums[f->arg];
        int i;
        /* (the longer names first: one name may begin another; of names as long, the first. The names that begin t
           are found in one pass and tried in that order - each try looked over all of them again: 1% of own SASS's
           time) */
        int small[256], *mi = small, *ml, nm = 0, r = 0, x, y;
        /* (one enumeration has 4096 names: BAR.RED's count) */
        if (e->n > 128)
            mi = (int *)malloc((size_t)e->n * 2 * sizeof(int));
        ml = mi + (e->n > 128 ? e->n : 128);
        for (i = 0; i < e->n; i++)
            if (e->val[i] && (!e->val[i][0] || e->val[i][0] == t[0])) {
                size_t l = strlen(e->val[i]);
                if (!strncmp(t, e->val[i], l)) {
                    for (y = nm; y > 0 && ml[y - 1] < (int)l; y--)
                        mi[y] = mi[y - 1], ml[y] = ml[y - 1];
                    mi[y] = i, ml[y] = (int)l;
                    nm++;
                }
            }
        for (x = 0; x < nm; x++)
            if (with(s, idx, (sass_u64)mi[x], q, t + ml[x])) {
                r = 1;
                break;
            }
        if (mi != small)
            free(mi);
        return r;
    }
    case SASS_K_BITSET: {
        const char *p = t;
        if (*p != '{')
            return 0;
        v = 0;
        p++;
        while (*p != '}') {
            sass_u64 b;
            if (!(n = rd_dec(p, &b)) || b >= w)
                return 0;
            v |= (sass_u64)1 << b;
            p += n;
            if (*p == ',')
                p++;
        }
        return with(s, idx, v, q, p + 1);
    }
    default:
        return go(s, q, t); /* (a field that is not written) */
    }
}

static int go(struct st *s, const struct seg *q, const char *t)
{
    const char *p, *end;
    struct seg rest;
    if (++s->steps > 200000)
        return 0;
    while (q && q->s == q->end)
        q = q->next;
    if (!q)
        return *t == 0;
    p = q->s;
    end = q->end;
    if (*p != '{') {
        if (*t != *p)
            return 0;
        rest.s = p + 1;
        rest.end = end;
        rest.next = q->next;
        return go(s, &rest, t + 1);
    }
    {
        int idx = -1, rflag = -1, pow2 = 0, neg = 0, have_eq = 0;
        sass_u64 eq = 0;
        p++;
        if (*p == 'r') {
            rflag = p[1] - '0';
            p += 2;
        } else {
            idx = 0;
            while (*p >= '0' && *p <= '9')
                idx = idx * 10 + (*p++ - '0');
        }
        if (*p == '^') {
            pow2 = 1;
            p++;
        }
        if (*p == '!' && p[1] == '=') {
            neg = 1;
            p++;
        }
        if (*p == '=') {
            have_eq = 1;
            p++;
            while (*p >= '0' && *p <= '9')
                eq = eq * 10 + (sass_u64)(*p++ - '0');
        }
        if (*p == '?') {
            const char *b = ++p;
            int depth = 1, way;
            struct seg body;
            while (p < end) {
                if (*p == '{')
                    depth++;
                if (*p == '}' && --depth == 0)
                    break;
                p++;
            }
            rest.s = p < end ? p + 1 : p;
            rest.end = end;
            rest.next = q->next;
            body.s = b;
            body.end = p;
            body.next = &rest;
            if (rflag >= 0) {
                unsigned ex0 = s->ex;
                s->ex |= 1u << rflag;
                if (go(s, &body, t))
                    return 1;
                s->ex = ex0;
                return go(s, &rest, t);
            }
            /* the test holds (way 1) or not (way 0) */
            for (way = 1; way >= 0; way--) {
                int on = neg ? !way : way; /* what the relation itself must be */
                struct chk k;
                int r;
                k.idx = (unsigned char)idx;
                k.pow2 = (unsigned char)pow2;
                k.have_eq = (unsigned char)have_eq;
                k.eq = eq;
                k.want = (unsigned char)on;
                if (s->known[idx]) {
                    if (rel(&k, s->f[idx]) != on)
                        continue;
                    return go(s, way ? &body : &rest, t);
                }
                if (!pow2 && (have_eq ? on : !on)) {
                    /* the field is one value: eq, or 0 */
                    r = with(s, idx, have_eq ? eq : 0, way ? &body : &rest, t);
                } else {
                    if (s->nchk == MAXCHK)
                        return 0;
                    s->chk[s->nchk++] = k;
                    r = go(s, way ? &body : &rest, t);
                    if (!r)
                        s->nchk--;
                }
                if (r)
                    return 1;
            }
            return 0;
        }
        {
            int raw = 0;
            if (*p == '#') {
                raw = p[1];
                p += 2;
            }
            rest.s = p < end && *p == '}' ? p + 1 : p;
            rest.end = end;
            rest.next = q->next;
            if (rflag >= 0 || idx < 0)
                return go(s, &rest, t);
            if (s->known[idx] && !raw) {
                /* (printed again: as text it must be the same; read it and compare) */
                return field(s, idx, raw, &rest, t);
            }
            return field(s, idx, raw, &rest, t);
        }
    }
}

/* The classes a text can be of, by its first two characters: those whose format starts so, and those whose fixed head
   is shorter than two characters (which any text may be), in the table's order - px_asm tried every one of the table's
   classes for each instruction, which was a fifth of the time own SASS took to make a kernel (cl_narrow assembles
   every instruction in each of its rounds). Made again when the table changes (sass_tab). */
static struct {
    const struct sass_class *tab;
    int n;
    unsigned short *head;   /* each class's fixed head's length */
    int *start, *list;      /* the candidates for the key k: list[start[k] .. start[k + 1]) */
} ix;
static int ix_key(const char *t) { return (unsigned char)t[0] & 127 ? ((unsigned char)t[0] & 127) << 7 | ((unsigned char)t[1] & 127) : 0; }
static void ix_build(void)
{
    enum { NK = 128 * 128 };
    int ci, k, nshort = 0, tot = 0, *cnt;
    free(ix.head), free(ix.start), free(ix.list);
    ix.tab = sass_classes, ix.n = sass_nclasses;
    ix.head = (unsigned short *)malloc((size_t)(ix.n + 1) * sizeof *ix.head);
    ix.start = (int *)calloc(NK + 1, sizeof *ix.start);
    cnt = (int *)calloc(NK, sizeof *cnt);
    for (ci = 0; ci < ix.n; ci++) {
        const char *f = sass_classes[ci].fmt;
        size_t h = 0;
        while (f[h] && f[h] != '{' && f[h] != ' ')
            h++;
        ix.head[ci] = (unsigned short)h;
        if (h < 2)
            nshort++;
        else
            cnt[ix_key(f)]++;
    }
    for (k = 0; k < NK; k++)
        ix.start[k] = tot, tot += cnt[k] + nshort;
    ix.start[NK] = tot;
    ix.list = (int *)malloc((size_t)(tot + 1) * sizeof *ix.list);
    memset(cnt, 0, NK * sizeof *cnt);
    for (ci = 0; ci < ix.n; ci++) {
        if (ix.head[ci] < 2) {
            for (k = 0; k < NK; k++)
                ix.list[ix.start[k] + cnt[k]++] = ci;
        } else {
            k = ix_key(sass_classes[ci].fmt);
            ix.list[ix.start[k] + cnt[k]++] = ci;
        }
    }
    free(cnt);
}

static char errbuf[300];

static int px_asm0(const char *line, sass_u64 pc, struct sass_insn *out, const char **err)
{
    char text[320];
    const char *t = line, *body;
    size_t n;
    int ci, guard = 0, gnot = 0, gu = 0, swb = -1, srb = -1, sbm = 0;
    unsigned pg = 7;
    while (*t == ' ' || *t == '\t')
        t++;
    n = strlen(t);
    while (n && (t[n - 1] == ' ' || t[n - 1] == '\t' || t[n - 1] == ';' || t[n - 1] == '\n'))
        n--;
    if (n >= sizeof text) {
        *err = "px_asm: a line too long";
        return 0;
    }
    memcpy(text, t, n);
    text[n] = 0;
    /* (" %wN" at the end: the result holds scoreboard counter N until it is written; " %rN": N is held until the
       sources are read; " %bN": not issued before counter N is zero. For what is late and what draining does
       not wait for: the mbarrier instructions, SYNCS.PHASECHK's predicate above all.) */
    while (n > 4 && text[n - 4] == ' ' && text[n - 3] == '%' && (text[n - 2] == 'w' || text[n - 2] == 'b' || text[n - 2] == 'r') && text[n - 1] >= '0' && text[n - 1] <= '5') {
        if (text[n - 2] == 'w')
            swb = text[n - 1] - '0';
        else if (text[n - 2] == 'r')
            srb = text[n - 1] - '0';
        else
            sbm |= 1 << (text[n - 1] - '0');
        n -= 4;
        text[n] = 0;
    }
    /* (".word128 0x" and 32 hexadecimal digits: the two words as they are, for an instruction the tables have
       no class for - the call of a function by its address, and the return address in front of it) */
    if (!strncmp(text, ".word128 0x", 11) && n == 43) {
        sass_u64 lo = 0, hi = 0;
        int k;
        for (k = 0; k < 32; k++) {
            int c = text[11 + k], d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
            if (d < 0) {
                *err = "px_asm: .word128 with something that is not a digit";
                return 0;
            }
            if (k < 16)
                hi = hi << 4 | (sass_u64)d;
            else
                lo = lo << 4 | (sass_u64)d;
        }
        (void)pc;
        memset(out, 0, sizeof *out);
        (void)sass_decode(lo, hi, out);
        /* (as it is, even where a table has a class for it - sm_8x's for CALL.ABS: px_elf finds the call so) */
        out->cls = -1;
        out->raw_lo = lo;
        out->raw_hi = hi;
        return 1;
    }
    body = text;
    if (text[0] == '@') {
        const char *p = text + 1;
        sass_u64 v;
        int k;
        if (*p == '!') {
            gnot = 1;
            p++;
        }
        if (*p == 'U') {
            gu = 1;
            p++;
        }
        if (p[0] == 'P' && p[1] == 'T') {
            pg = 7;
            p += 2;
        } else if (p[0] == 'P' && (k = rd_dec(p + 1, &v)) != 0 && v < 7) {
            pg = (unsigned)v;
            p += 1 + k;
        } else
            p = 0;
        if (p && *p == ' ') {
            guard = 1;
            body = p + 1;
        }
    }
    if (sass_nclasses < 0)
        sass_tab(120);
    if (ix.tab != sass_classes || ix.n != sass_nclasses)
        ix_build();
    {
        /* (a class of its own guard reads the whole text, the others what follows the guard: both keys) */
        const int kb = ix_key(body), kt = ix_key(text);
        int ib = ix.start[kb], eb = ix.start[kb + 1], it = ix.start[kt], et = ix.start[kt + 1];
    for (;;) {
        const struct sass_class *c;
        struct st s;
        struct seg q;
        const char *src = body;
        size_t head;
        int k;
        sass_u64 lo, hi;
        struct sass_insn in, back;
        /* (the next class in the table's order of the two lists: one of its own guard from the text's, another
           from the body's) */
        while (ib < eb && (sass_classes[ix.list[ib]].flags & SASS_CF_OWNGUARD))
            ib++;
        while (it < et && !(sass_classes[ix.list[it]].flags & SASS_CF_OWNGUARD))
            it++;
        if (ib >= eb && it >= et)
            break;
        ci = it >= et || (ib < eb && ix.list[ib] < ix.list[it]) ? ix.list[ib++] : ix.list[it++];
        c = &sass_classes[ci];
        if (c->flags & SASS_CF_OWNGUARD)
            src = text;
        else if (guard && (!!(c->flags & SASS_CF_UGUARD)) != gu)
            continue;
        head = ix.head[ci];
        if (strncmp(src, c->fmt, head))
            continue;
        memset(&s, 0, sizeof s);
        s.c = c;
        s.pc = pc;
        q.s = c->fmt;
        q.end = c->fmt + strlen(c->fmt);
        q.next = 0;
        if (!go(&s, &q, src))
            continue;
        memset(&in, 0, sizeof in);
        in.cls = ci;
        for (k = 0; k < c->nf; k++) {
            sass_u64 v = s.known[k] ? s.f[k] : 0;
            if (!s.known[k] && !chk_ok(&s, k, v)) {
                /* a field the text shows only through conditions: the least value they allow */
                int i2, found = 0;
                for (v = 1; v < 4 && !found; v++)
                    if (fits(&c->f[k], v) && chk_ok(&s, k, v))
                        found = 1, v--;
                for (i2 = 0; i2 < s.nchk && !found; i2++)
                    if (s.chk[i2].idx == k && fits(&c->f[k], s.chk[i2].eq) && chk_ok(&s, k, s.chk[i2].eq)) {
                        v = s.chk[i2].eq;
                        found = 1;
                    }
                if (!found)
                    break;
            }
            if (!s.known[k] && c->f[k].kind == SASS_K_ENUM) {
                /* an enumeration the text does not show (MOV.64's lane mask): the value written as nothing */
                const struct sass_enum *e = &sass_enums[c->f[k].arg];
                int i2;
                if (!(v < (sass_u64)e->n && e->val[v] && !*e->val[v]))
                    for (i2 = 0; i2 < e->n; i2++)
                        if (e->val[i2] && !*e->val[i2] && chk_ok(&s, k, (sass_u64)i2)) {
                            v = (sass_u64)i2;
                            break;
                        }
            }
            in.f[k] = v;
        }
        if (k < c->nf)
            continue;
        if (c->flags & SASS_CF_OWNGUARD) {
            in.pg = 7;
            in.pg_not = 0;
        } else {
            in.pg = guard ? pg : 7;
            in.pg_not = (unsigned)(guard && gnot);
        }
        in.wbar = swb >= 0 ? (unsigned)swb : 7;
        in.rbar = srb >= 0 ? (unsigned)srb : 7;
        if (sbm)
            in.wait = (unsigned)sbm;
        if (s.ex) {
            in.noyield = 1;
            in.ex = s.ex;
        }
        /* the words must be this class's, with these fields */
        sass_encode(&in, &lo, &hi);
        if (sass_decode(lo, hi, &back) != SASS_OK || back.cls != ci)
            continue;
        for (k = 0; k < c->nf && back.f[k] == in.f[k]; k++)
            ;
        if (k < c->nf || back.pg != in.pg || back.pg_not != in.pg_not)
            continue;
        *out = in;
        return 1;
    }
    }
    {
        /* IMAD with an immediate multiplier, written plain: the machine's text names it by its operands (IMAD.MOV
           when a is RZ or the multiplier 0, or 1 with no addend; IMAD.IADD for 1 with one; IMAD.SHL for another
           power of two with no addend, but 0x10000 and 0x80000000), and the plain name is no form of it. Written
           as the machine's name, once. (The register allocator puts a constant in a product's operand: pxgen's
           mul.lo by 0, 1, 2, 4, 256 were refused.) */
        const char *p = body;
        char nt[300], a[32], c[32];
        unsigned long m;
        int u32, na, nc;
        if (strncmp(p, "IMAD ", 5) && strncmp(p, "IMAD.U32 ", 9))
            goto refused;
        u32 = p[4] == '.';
        p = strchr(p, ',');
        if (!p || sscanf(p, ", %31[^,], 0x%lx, %31s%n", a, &m, c, &nc) < 3 || p[nc] || m > 0xffffffffUL)
            goto refused;
        na = !strncmp(a, "RZ", 2) && (!a[2] || a[2] == '.');
        {
            const char *cc = c[0] == '-' ? c + 1 : c;
            int crz = !strncmp(cc, "RZ", 2) && (!cc[2] || cc[2] == '.');
            const char *mod = na || !m || (m == 1 && crz) ? ".MOV"
                              : m == 1 ? ".IADD"
                              : crz && !(m & (m - 1)) && m != 0x10000UL && m != 0x80000000UL ? ".SHL" : 0;
            if (!mod || strlen(text) > 250)
                goto refused;
            sprintf(nt, "%.*sIMAD%s%s%s", (int)(body - text), text, mod, u32 ? ".U32" : "", body + (u32 ? 8 : 4));
            if (px_asm0(nt, pc, out, err))
                return 1;
        }
    }
refused:
    sprintf(errbuf, "px_asm: no instruction is written so: %.240s", text);
    *err = errbuf;
    return 0;
}

/* The instructions assembled lately, by their text, address and tables: px_isel's cleanup and the register
   allocator assemble the same lines again and again (to know an instruction's roles, whether a narrower form
   exists). A slot holds the last line hashed to it, what came of it and the error, if any. */
#define AC_N 8192
#define AC_LINE 120
static struct ac {
    const struct sass_class *tab;
    sass_u64 pc;
    char line[AC_LINE];
    int ok;            /* 0 empty, 1 assembled, 2 refused */
    int anypc;         /* no field relative to pc was read: the same at any pc */
    const char *err;   /* refused: the error (errbuf: msg) */
    char *msg;
    struct sass_insn in;
} *ac;

int px_asm(const char *line, sass_u64 pc, struct sass_insn *out, const char **err)
{
    size_t n = strlen(line);
    unsigned long h = 1469598103u;
    const unsigned char *p;
    struct ac *e, *e0;
    int r;
    if (n >= AC_LINE || (!ac && !(ac = (struct ac *)calloc(AC_N, sizeof *ac))))
        return px_asm0(line, pc, out, err);
    for (p = (const unsigned char *)line; *p; p++)
        h = (h ^ *p) * 1099511628211u;
    {
        /* (first the slot of what read no address-relative field: the same at any address - the most; a line at
           many addresses was assembled again at each, a tenth of px_asm0's work) */
        unsigned long h0 = h ^ h >> 29;
        e = &ac[h0 & (AC_N - 1)];
        if (e->ok && e->anypc && e->tab == sass_classes && !strcmp(e->line, line)) {
            if (e->ok == 1) {
                *out = e->in;
                return 1;
            }
            if (e->err == errbuf)
                strcpy(errbuf, e->msg);
            *err = e->err;
            return 0;
        }
        e0 = e;
    }
    h ^= (unsigned long)pc * 0x9e3779b97f4a7c15UL;
    h ^= h >> 29;
    e = &ac[h & (AC_N - 1)];
    if (e->ok && !e->anypc && e->tab == sass_classes && e->pc == pc && !strcmp(e->line, line)) {
        if (e->ok == 1) {
            *out = e->in;
            return 1;
        }
        if (e->err == errbuf)
            strcpy(errbuf, e->msg);
        *err = e->err;
        return 0;
    }
    px_asm_relseen = 0;
    r = px_asm0(line, pc, out, err);
    if (!px_asm_relseen)
        e = e0;
    free(e->msg);
    e->msg = 0;
    e->ok = 0;
    if (!r && *err == errbuf && !(e->msg = (char *)malloc(strlen(errbuf) + 1)))
        return r;
    e->tab = sass_classes;
    e->pc = pc;
    e->anypc = !px_asm_relseen;
    memcpy(e->line, line, n + 1);
    if (r) {
        e->ok = 1;
        e->in = *out;
    } else {
        e->ok = 2;
        e->err = *err;
        if (e->msg)
            strcpy(e->msg, errbuf);
    }
    return r;
}

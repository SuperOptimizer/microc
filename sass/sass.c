/* sass.c - decode, encode and print sm_120(a) SASS from the class tables. */
#include "sass.h"

const struct sass_class *sass_classes = sass120_classes;
int sass_nclasses = -1; /* (-1 until the first sass_tab: sass_decode and px_asm take sm_120's then) */
const struct sass_enum *sass_enums = sass120_enums;
int sass_sm = 120;

static int tab_sm = 0;

int sass_tab(int sm)
{
    int was = tab_sm;
    if (sm >= 120 && sm < 130) {
        sass_classes = sass120_classes, sass_nclasses = sass120_nclasses, sass_enums = sass120_enums;
        tab_sm = 120;
    } else if (sm == 80 || sm == 86 || sm == 87 || sm == 89) {
        sass_classes = sass89_classes, sass_nclasses = sass89_nclasses, sass_enums = sass89_enums;
        tab_sm = 89;
    } else if (sm >= 100 && sm < 110) {
        sass_classes = sass103_classes, sass_nclasses = sass103_nclasses, sass_enums = sass103_enums;
        tab_sm = 103;
    }
    return was;
}

int sass_set_sm(int sm)
{
    if (!(sm >= 120 && sm < 130) && !(sm >= 100 && sm < 110) && sm != 80 && sm != 86 && sm != 87 && sm != 89)
        return 0;
    sass_sm = sm;
    sass_tab(sm);
    return sm;
}

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* bits [pos, pos+len) of the 128-bit word, len <= 64 */
static sass_u64 getbits(sass_u64 lo, sass_u64 hi, unsigned pos, unsigned len)
{
    sass_u64 v;
    if (len == 0) return 0;
    if (pos >= 64) {
        v = hi >> (pos - 64);
    } else {
        v = lo >> pos;
        if (pos && pos + len > 64) v |= hi << (64 - pos);
    }
    if (len < 64) v &= (((sass_u64)1) << len) - 1;
    return v;
}

static void putbits(sass_u64 *lo, sass_u64 *hi, unsigned pos, unsigned len, sass_u64 v)
{
    if (len == 0) return;
    if (len < 64) v &= (((sass_u64)1) << len) - 1;
    if (pos >= 64) {
        *hi |= v << (pos - 64);
    } else {
        *lo |= v << pos;
        if (pos && pos + len > 64) *hi |= v >> (64 - pos);
    }
}

/* bits of the fields all classes share */
#define COMMON_LO ((sass_u64)0xf000)
#define COMMON_HI (((sass_u64)3 << (102 - 64)) | ((sass_u64)0xfffff << (105 - 64)))

int sass_decode(sass_u64 lo, sass_u64 hi, struct sass_insn *in)
{
    int i, j;
    const struct sass_class *c = 0;

    memset(in, 0, sizeof *in);
    in->pg = (unsigned)getbits(lo, hi, 12, 3);
    in->pg_not = (unsigned)getbits(lo, hi, 15, 1);
    in->pm = (unsigned)getbits(lo, hi, 102, 2);
    in->stall = (unsigned)getbits(lo, hi, 105, 4);
    in->noyield = (unsigned)getbits(lo, hi, 109, 1);
    in->wbar = (unsigned)getbits(lo, hi, 110, 3);
    in->rbar = (unsigned)getbits(lo, hi, 113, 3);
    in->wait = (unsigned)getbits(lo, hi, 116, 6);
    in->ex = (unsigned)getbits(lo, hi, 122, 3);

    if (sass_nclasses < 0)
        sass_tab(120);
    {
        /* (the classes in order whose low 12 bits can match each value of the low 12 bits - the opcode, mostly: the
           search over all classes was 0.6% of own SASS's time; the first match is the same one) */
        static const struct sass_class *icl;
        static int inc = -1, *ih, *il;
        int o_, x_;
        if (icl != sass_classes || inc != sass_nclasses) {
            int n_ = 0;
            free(ih), free(il);
            ih = (int *)calloc(4097, sizeof(int));
            for (x_ = 0; x_ < sass_nclasses; x_++)
                for (o_ = 0; o_ < 4096; o_++)
                    if (((sass_u64)o_ & sass_classes[x_].mask_lo & 0xfff) == (sass_classes[x_].val_lo & 0xfff))
                        ih[o_ + 1]++, n_++;
            for (o_ = 0; o_ < 4096; o_++)
                ih[o_ + 1] += ih[o_];
            il = (int *)malloc(((size_t)n_ + 1) * sizeof(int));
            {
                int *fill = (int *)malloc(4096 * sizeof(int));
                memcpy(fill, ih, 4096 * sizeof(int));
                for (x_ = 0; x_ < sass_nclasses; x_++)
                    for (o_ = 0; o_ < 4096; o_++)
                        if (((sass_u64)o_ & sass_classes[x_].mask_lo & 0xfff) == (sass_classes[x_].val_lo & 0xfff))
                            il[fill[o_]++] = x_;
                free(fill);
            }
            icl = sass_classes, inc = sass_nclasses;
        }
        o_ = (int)(lo & 0xfff);
        i = sass_nclasses;
        for (x_ = ih[o_]; x_ < ih[o_ + 1]; x_++) {
            c = &sass_classes[il[x_]];
            if ((lo & c->mask_lo) == c->val_lo && (hi & c->mask_hi) == c->val_hi) {
                i = il[x_];
                break;
            }
        }
        if (i < sass_nclasses)
            c = &sass_classes[i];
    }
    if (i == sass_nclasses) {
        in->cls = -1;
        in->raw_lo = lo;
        in->raw_hi = hi;
        return SASS_E_UNKNOWN;
    }
    in->cls = i;
    for (j = 0; j < c->nf; j++) {
        const struct sass_field *f = &c->f[j];
        sass_u64 v = 0;
        unsigned sh = 0, k;
        for (k = 0; k < f->nr; k++) {
            v |= getbits(lo, hi, f->r[k][0], f->r[k][1]) << sh;
            sh += f->r[k][1];
        }
        in->f[j] = v;
    }
    if ((lo & ~(c->use_lo | COMMON_LO)) || (hi & ~(c->use_hi | COMMON_HI))) {
        in->raw_lo = lo;
        in->raw_hi = hi;
        return SASS_E_STRAY;
    }
    return SASS_OK;
}

/* What an instruction is, as the words of a key (SASS_KEYW at most): the tables in use, the class, the guard, pm and
   the reuse bits, and the class's fields - all that sass_print reads, not the stall counts and barriers. The number
   of words. For the caches of what is worked out from the text of an instruction (roles.c, sched.c). */
int sass_insn_key(const struct sass_insn *in, sass_u64 *k)
{
    int j, n = 0, nf = in->cls >= 0 ? sass_classes[in->cls].nf : 0;
    k[n++] = (sass_u64)(size_t)sass_classes;
    k[n++] = (sass_u64)(unsigned)in->cls | (sass_u64)in->pg << 32;
    k[n++] = (sass_u64)in->pg_not | (sass_u64)in->pm << 32;
    k[n++] = (sass_u64)in->noyield | (sass_u64)in->ex << 32;
    if (in->cls < 0) {
        k[n++] = in->raw_lo;
        k[n++] = in->raw_hi;
    }
    for (j = 0; j < nf; j++) k[n++] = in->f[j];
    return n;
}

sass_u64 sass_key_hash(const sass_u64 *k, int n)
{
    sass_u64 h = 0x9e3779b97f4a7c15UL;
    int i;
    for (i = 0; i < n; i++) {
        h ^= k[i];
        h *= 0xff51afd7ed558ccdUL;
        h ^= h >> 32;
    }
    return h;
}

void sass_encode(const struct sass_insn *in, sass_u64 *lo, sass_u64 *hi)
{
    const struct sass_class *c;
    int j;

    if (in->cls < 0) {
        *lo = in->raw_lo;
        *hi = in->raw_hi;
        return;
    }
    c = &sass_classes[in->cls];
    *lo = c->val_lo;
    *hi = c->val_hi;
    for (j = 0; j < c->nf; j++) {
        const struct sass_field *f = &c->f[j];
        unsigned sh = 0, k;
        for (k = 0; k < f->nr; k++) {
            putbits(lo, hi, f->r[k][0], f->r[k][1], in->f[j] >> sh);
            sh += f->r[k][1];
        }
    }
    putbits(lo, hi, 12, 3, in->pg);
    putbits(lo, hi, 15, 1, in->pg_not);
    putbits(lo, hi, 102, 2, in->pm);
    putbits(lo, hi, 105, 4, in->stall);
    putbits(lo, hi, 109, 1, in->noyield);
    putbits(lo, hi, 110, 3, in->wbar);
    putbits(lo, hi, 113, 3, in->rbar);
    putbits(lo, hi, 116, 6, in->wait);
    putbits(lo, hi, 122, 3, in->ex);
}

/* ---- printing ---------------------------------------------------------- */

static char *puts_(char *p, const char *s)
{
    while (*s) *p++ = *s++;
    return p;
}

/* (sprintf's "%lu" and "%lx": the printer runs for every instruction assembled and printed back, and sprintf was a
   twentieth of own SASS's time) */
static char *put_u(char *p, sass_u64 v)
{
    char t[24];
    int k = 0;
    do
        t[k++] = (char)('0' + v % 10);
    while ((v /= 10) != 0);
    while (k > 0) *p++ = t[--k];
    *p = 0;
    return p;
}
static char *put_x(char *p, sass_u64 v)
{
    char t[20];
    int k = 0;
    *p++ = '0', *p++ = 'x';
    do
        t[k++] = "0123456789abcdef"[v & 15];
    while ((v >>= 4) != 0);
    while (k > 0) *p++ = t[--k];
    *p = 0;
    return p;
}

static double bits_to_f32(unsigned v)
{
    float f;
    memcpy(&f, &v, 4);
    return f;
}

static double bits_to_f64(sass_u64 v)
{
    double d;
    memcpy(&d, &v, 8);
    return d;
}

static double half_to_double(unsigned h)
{
    unsigned s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    unsigned bits;
    if (e == 0) {
        if (m == 0) {
            bits = s << 31;
        } else {
            int k = 0;
            while (!(m & 1024)) {
                m <<= 1;
                k++;
            }
            m &= 1023;
            bits = (s << 31) | ((unsigned)(127 - 15 - k + 1) << 23) | (m << 13);
        }
    } else if (e == 31) {
        bits = (s << 31) | 0x7f800000u | (m << 13);
    } else {
        bits = (s << 31) | ((e - 15 + 127) << 23) | (m << 13);
    }
    return bits_to_f32(bits);
}

/* Floating immediates as nvdisasm writes them: "%.20g" below 1e9 in
 * magnitude and "%.20e" from there up, "-0.0 " for negative zero, and
 * "+INF " / "-QNAN " / "+SNAN " for the rest (each with a trailing blank).
 * expbits/mantbits describe the encoding v is in. */
static char *put_fp(char *p, double d, sass_u64 v, int expbits, int mantbits)
{
    sass_u64 sign = (v >> (expbits + mantbits)) & 1;
    sass_u64 e = (v >> mantbits) & ((((sass_u64)1) << expbits) - 1);
    sass_u64 m = v & ((((sass_u64)1) << mantbits) - 1);
    if (e == (((sass_u64)1) << expbits) - 1) {
        *p++ = sign ? '-' : '+';
        if (m == 0) return puts_(p, "INF ");
        return puts_(p, (m >> (mantbits - 1)) & 1 ? "QNAN " : "SNAN ");
    }
    if (e == 0 && m == 0) return puts_(p, sign ? "-0.0 " : "0");
    if (d >= 1e9 || d <= -1e9) return p + sprintf(p, "%.20e", d);
    return p + sprintf(p, "%.20g", d);
}

static char *put_field(char *p, const struct sass_field *f, sass_u64 v, sass_u64 pc)
{
    unsigned w = f->width;
    switch (f->kind) {
    case SASS_K_REG:
        if (v == 255) return puts_(p, "RZ");
        return put_u(puts_(p, "R"), v);
    case SASS_K_UREG:
        if (v == (((sass_u64)1) << w) - 1) return puts_(p, "URZ");
        return put_u(puts_(p, "UR"), v);
    case SASS_K_PRED:
        if (v == 7) return puts_(p, "PT");
        return put_u(puts_(p, "P"), v);
    case SASS_K_UPRED:
        if (v == 7) return puts_(p, "UPT");
        return put_u(puts_(p, "UP"), v);
    case SASS_K_BREG:
        return put_u(puts_(p, "B"), v);
    case SASS_K_HEX:
        return put_x(p, v);
    case SASS_K_SCALED:
        return put_x(p, v << f->arg);
    case SASS_K_DEC:
        return put_u(p, v);
    case SASS_K_SHEX:
        if (w < 64 && (v >> (w - 1)) & 1)
            return put_x(puts_(p, "-"), ((((sass_u64)1) << w) - v) << f->arg);
        if (w == 64 && (long)v < 0) return put_x(puts_(p, "-"), ((sass_u64)0 - v) << f->arg);
        return put_x(p, v << f->arg);
    case SASS_K_MEMOFF:
        if (v == 0) return p;
        if (w < 64 && (v >> (w - 1)) & 1) return put_x(puts_(p, "+-"), ((((sass_u64)1) << w) - v) << f->arg);
        return put_x(puts_(p, "+"), v << f->arg);
    case SASS_K_UMEMOFF:
        if (v == 0) return p;
        return put_x(puts_(p, "+"), v << f->arg);
    case SASS_K_REL: {
        sass_u64 t = v;
        if (w < 64 && (v >> (w - 1)) & 1) t = v | ~((((sass_u64)1) << w) - 1);
        t = pc + 16 + (t << f->arg);
        if ((long)t < 0) return put_x(puts_(p, "-"), (sass_u64)0 - t);
        return put_x(p, t);
    }
    case SASS_K_F32:
        return put_fp(p, bits_to_f32((unsigned)v), v, 8, 23);
    case SASS_K_F64HI:
        return put_fp(p, bits_to_f64(v << 32), v, 11, 20);
    case SASS_K_BF16:
        return put_fp(p, bits_to_f32((unsigned)v << 16), v, 8, 7);
    case SASS_K_F16:
        return put_fp(p, half_to_double((unsigned)v), v, 5, 10);
    case SASS_K_ENUM: {
        const struct sass_enum *e = &sass_enums[f->arg];
        if (v < (sass_u64)e->n && e->val[v]) return puts_(p, e->val[v]);
        return p + sprintf(p, "<%s:%lu>", e->name, v);
    }
    case SASS_K_BITSET: {
        int i, first = 1;
        *p++ = '{';
        for (i = 0; i < (int)w; i++)
            if ((v >> i) & 1) {
                if (!first) *p++ = ',';
                p += sprintf(p, "%d", i);
                first = 0;
            }
        *p++ = '}';
        return p;
    }
    default:
        return p;
    }
}

/* Run the text template s[0..n).  "{f}" prints field f; "{f?body}",
 * "{f=v?body}", "{f!=v?body}" and "{f^?body}" (f is a power of two) run
 * body (which may nest) when the test holds; f is a field index or r0..r2
 * for the reuse flags; "{f#x}" prints f as plain hexadecimal. */
static char *run_fmt(const struct sass_insn *in, const struct sass_class *c, const char *s,
                     const char *end, sass_u64 pc, char *p)
{
    while (s < end) {
        sass_u64 v, eq = 0;
        int idx = -1, have_eq = 0, neg = 0;
        if (*s != '{') {
            *p++ = *s++;
            continue;
        }
        s++;
        if (*s == 'r') {
            v = in->noyield ? (in->ex >> (s[1] - '0')) & 1 : 0;
            s += 2;
        } else {
            idx = 0;
            while (*s >= '0' && *s <= '9') idx = idx * 10 + (*s++ - '0');
            v = in->f[idx];
        }
        if (*s == '^') {
            /* "{n^?text}": the value is a power of two */
            v = (v != 0 && (v & (v - 1)) == 0);
            s++;
        }
        if (*s == '!' && s[1] == '=') {
            neg = 1;
            s++;
        }
        if (*s == '=') {
            have_eq = 1;
            s++;
            while (*s >= '0' && *s <= '9') eq = eq * 10 + (sass_u64)(*s++ - '0');
        }
        if (*s == '?') {
            const char *b = ++s;
            int depth = 1, on = have_eq ? (v == eq) : (v != 0);
            if (neg) on = !on;
            while (s < end) {
                if (*s == '{') depth++;
                if (*s == '}' && --depth == 0) break;
                s++;
            }
            if (on) p = run_fmt(in, c, b, s, pc, p);
        } else if (*s == '#' && idx >= 0) {
            /* "{n#x}": plain hexadecimal whatever the field's kind;
             * "{n#s}": the same, signed in the field's width;
             * "{n#b}" / "{n#h}": as a bfloat16 / IEEE half */
            const struct sass_field *f = &c->f[idx];
            unsigned w = f->width;
            if (s[1] == 'b') {
                p = put_fp(p, bits_to_f32((unsigned)v << 16), v, 8, 7);
            } else if (s[1] == 'h') {
                p = put_fp(p, half_to_double((unsigned)v), v, 5, 10);
            } else if (s[1] == 's' && w < 64 && ((v >> (w - 1)) & 1)) {
                p += sprintf(p, "-0x%lx", (((sass_u64)1) << w) - v);
            } else {
                p += sprintf(p, "0x%lx", v << (f->kind == SASS_K_UMEMOFF ? f->arg : 0));
            }
            s += 2;
        } else if (idx >= 0) {
            p = put_field(p, &c->f[idx], v, pc);
        }
        if (s < end && *s == '}') s++;
    }
    return p;
}

void sass_print(const struct sass_insn *in, sass_u64 pc, char *buf)
{
    const struct sass_class *c;
    char *p = buf;

    if (in->cls < 0) {
        sprintf(buf, ".word128 0x%016lx%016lx", in->raw_hi, in->raw_lo);
        return;
    }
    c = &sass_classes[in->cls];
    if (!(c->flags & SASS_CF_OWNGUARD) && (in->pg != 7 || in->pg_not)) {
        *p++ = '@';
        if (in->pg_not) *p++ = '!';
        if (c->flags & SASS_CF_UGUARD) *p++ = 'U';
        if (in->pg == 7)
            p = puts_(p, "PT ");
        else
            p += sprintf(p, "P%u ", in->pg);
    }
    p = run_fmt(in, c, c->fmt, c->fmt + strlen(c->fmt), pc, p);
    *p = 0;
}

void sass_print_ctl(const struct sass_insn *in, char *buf)
{
    int i;
    char *p = buf;
    *p++ = '[';
    *p++ = 'B';
    for (i = 0; i < 6; i++) *p++ = (in->wait >> i) & 1 ? (char)('0' + i) : '-';
    p += sprintf(p, ":R%c:W%c:%c:S%02u", in->rbar == 7 ? '-' : (char)('0' + in->rbar),
                 in->wbar == 7 ? '-' : (char)('0' + in->wbar), in->noyield ? '-' : 'Y', in->stall);
    if (in->ex) p += sprintf(p, ":X%u", in->ex);
    if (in->pm) p += sprintf(p, ":PM%u", in->pm);
    *p++ = ']';
    *p = 0;
}

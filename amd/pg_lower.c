/* pg_lower.c - the flattened kernel (pg_flat.c) into machine instructions on virtual registers (pg.h says how a CUDA
   kernel runs here: masks of blocks, every value in vector registers). Each PTX statement becomes a short sequence
   written as assembler text with virtual registers (%vN.k:w) and parsed (gcn_parse). Loads are waited for at once
   (correctness first: the scoreboard that waits at the first use is later work). */
#include "pgi.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- emitting ---- */
static int labcb(void *ctx, const char *name)
{
    (void)ctx;
    return atoi(name + 1);
}

static void put(struct pg_ctx *c, const struct gmi *m)
{
    c->mi = (struct gmi *)pg_grow(c->mi, c->nmi, &c->cmi, sizeof *c->mi);
    c->mblk = (int *)realloc(c->mblk, (size_t)c->cmi * sizeof(int));
    c->mflag = (unsigned char *)realloc(c->mflag, (size_t)c->cmi);
    c->mi[c->nmi] = *m;
    c->mblk[c->nmi] = c->curblk;
    c->mflag[c->nmi] = (unsigned char)c->eflag;
    c->nmi++;
}

static void E(struct pg_ctx *c, const char *fmt, ...)
{
    char buf[512];
    struct gmi m;
    const char *err = 0;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (gcn_parse(c->t, buf, &m, labcb, c, &err))
        pg_fail(c, "internal: \"%s\": %s", buf, err ? err : "?");
    put(c, &m);
    c->nlit = 0;
}

static void LAB(struct pg_ctx *c, int n)
{
    struct gmi m;
    memset(&m, 0, sizeof m);
    m.op = G_LABEL;
    m.imm = n;
    m.d[0] = m.d[1] = GR_NONE;
    m.s[0] = m.s[1] = m.s[2] = m.s[3] = GR_NONE;
    put(c, &m);
}

static void KILL(struct pg_ctx *c, int v)
{
    struct gmi m;
    memset(&m, 0, sizeof m);
    m.op = G_LABEL;
    m.imm = -1;
    m.nd = 1;
    m.d[0] = GR_VV(v * 4);
    m.dw[0] = c->vr[v].nd;
    m.d[1] = GR_NONE;
    m.s[0] = m.s[1] = m.s[2] = m.s[3] = GR_NONE;
    {
        int f = c->eflag;
        c->eflag |= MF_KILL;
        put(c, &m);
        c->eflag = f;
    }
}

static int newlab(struct pg_ctx *c)
{
    return c->nmlab++;
}

/* a virtual register's text: part k, w dwords */
static char rbuf[64][40];
static int rbi;
static const char *R(int v, int part, int w)
{
    char *b = rbuf[rbi++ & 63];
    if (w > 1)
        sprintf(b, "%%v%d.%d:%d", v, part, w);
    else
        sprintf(b, "%%v%d.%d", v, part);
    return b;
}
#define R1(v) R(v, 0, 1)
#define R2(v) R(v, 0, 2)

static int T(struct pg_ctx *c, int nd)
{
    return pg_newvreg(c, nd == 2 ? K_B64 : nd == 4 ? K_B128 : K_B32);
}

/* a scalar temporary of n (1, 2, 4, 8) dwords, aligned as SMEM wants */
static int ST(struct pg_ctx *c, int n)
{
    int a = n > 4 ? 4 : n, s = (c->sround + a - 1) / a * a;
    if (s + n > PG_ST + 32 - 2) /* (s38 s39 are the loops') */
        s = PG_ST;
    c->sround = s + n;
    return s;
}
static char sbuf[16][24];
static int sbi;
static const char *SR(int s, int n)
{
    char *b = sbuf[sbi++ & 15];
    if (n > 1)
        sprintf(b, "s[%d:%d]", s, s + n - 1);
    else
        sprintf(b, "s%d", s);
    return b;
}

/* ---- the PTX statement ---- */
struct opn {
    char buf[128];
    const char *base;
    const char *m[16];
    int nm;
};
static void opsplit(const char *op, struct opn *o)
{
    char *p;
    snprintf(o->buf, sizeof o->buf, "%s", op);
    o->base = o->buf;
    o->nm = 0;
    for (p = o->buf; *p; p++)
        if (*p == '.') {
            *p = 0;
            if (o->nm < 16)
                o->m[o->nm++] = p + 1;
        }
}
static int has(const struct opn *o, const char *m)
{
    int i;
    for (i = 0; i < o->nm; i++)
        if (!strcmp(o->m[i], m))
            return 1;
    return 0;
}
static int istype(const char *t)
{
    static const char *ty[] = {"s8", "s16", "s32", "s64", "u8", "u16", "u32", "u64", "b8", "b16", "b32", "b64", "b128", "f16", "f16x2",
                               "bf16", "bf16x2", "f32", "f64", "pred", "tf32", "e4m3", "e5m2", 0};
    int i;
    for (i = 0; ty[i]; i++)
        if (!strcmp(ty[i], t))
            return 1;
    return 0;
}
/* the k-th type of the modifiers (cvt has two), or "" */
static const char *otype(const struct opn *o, int k)
{
    int i;
    for (i = 0; i < o->nm; i++)
        if (istype(o->m[i]) && !k--)
            return o->m[i];
    return "";
}
static int tbits(const char *t)
{
    if (!strcmp(t, "pred"))
        return 1;
    if (!strcmp(t, "f16x2") || !strcmp(t, "bf16x2"))
        return 32;
    return atoi(t + strcspn(t, "0123456789"));
}
#define TFLOAT(t) ((t)[0] == 'f' || ((t)[0] == 'b' && (t)[1] == 'f'))
#define TSIGNED(t) ((t)[0] == 's')

static struct qst *cur;
static int A(struct pg_ctx *c, int k)
{
    int i = cur->op0, j;
    for (j = 0; j < k; j++)
        i += c->q[i].kind == Q_VEC ? 1 + c->q[i].n : 1;
    return i;
}

/* ---- values ---- */
static int hid(struct pg_ctx *c)
{
    return (int)((c->kargs + 7) & ~7u);
}

/* s_load of n dwords at kernarg offset off into scalar temporaries; returns the first */
static int kload(struct pg_ctx *c, unsigned off, int n)
{
    int s = ST(c, n);
    const char *nm = n == 1 ? "s_load_dword" : n == 2 ? "s_load_dwordx2" : n == 4 ? "s_load_dwordx4" : "s_load_dwordx8";
    E(c, "%s %s, s[0:1], 0x%x", nm, SR(s, n), off);
    E(c, "s_waitcnt lgkmcnt(0)");
    return s;
}

/* the address of the device global gi (+off) into v (2 dwords) */
static void gaddr(struct pg_ctx *c, int gi, long long off, int v)
{
    int s = kload(c, (unsigned)hid(c) + PG_H_GTAB, 2), s2 = ST(c, 2);
    E(c, "s_load_dwordx2 %s, %s, 0x%x", SR(s2, 2), SR(s, 2), gi * 8);
    E(c, "s_waitcnt lgkmcnt(0)");
    if (off) {
        E(c, "s_add_u32 %s, %s, %d", SR(s2, 1), SR(s2, 1), (int)(unsigned)off);
        E(c, "s_addc_u32 %s, %s, %d", SR(s2 + 1, 1), SR(s2 + 1, 1), (int)(unsigned)(off >> 32));
    }
    E(c, "v_mov_b32 %s, %s", R(v, 0, 1), SR(s2, 1));
    E(c, "v_mov_b32 %s, %s", R(v, 1, 1), SR(s2 + 1, 1));
}

static void imm2(struct pg_ctx *c, int v, int nd, unsigned long long x)
{
    int k;
    for (k = 0; k < nd; k++)
        E(c, "v_mov_b32 %s, %d", R(v, k, 1), (int)(unsigned)(x >> (32 * k)));
}

static void special(struct pg_ctx *c, const char *n, int v, int nd);
static void symaddr(struct pg_ctx *c, const struct qop *q, int v, int nd);

/* the operand at qi in a vector register of nd dwords (its own, or a temporary with it) */
static int opv(struct pg_ctx *c, int qi, int nd)
{
    struct qop *q = &c->q[qi];
    int v, save = c->nlit;
    if (q->kind == Q_REG && !q->neg)
        return q->reg;
    v = T(c, nd);
    switch (q->kind) {
    case Q_REG: /* !%p */
        E(c, "v_xor_b32 %s, 1, %s", R1(v), R1(q->reg));
        break;
    case Q_IMM:
    case Q_FIMM: {
        unsigned long long x = (unsigned long long)q->v;
        if (q->kind == Q_FIMM && q->w == 4 && nd == 2) { /* (an f32 constant for an f64: as nvcc means it) */
            union { unsigned u; float f; } a;
            union { double d; unsigned long long u; } b;
            a.u = (unsigned)x;
            b.d = a.f;
            x = b.u;
        }
        imm2(c, v, nd, x);
        break;
    }
    case Q_SREG:
        special(c, q->s, v, nd);
        break;
    case Q_SYM:
        symaddr(c, q, v, nd);
        break;
    default:
        pg_fail(c, "line %d: an operand not understood", cur->line);
    }
    c->nlit = save;
    return v;
}

/* a 32-bit source: dword part of the operand, as text (a register, or a number, inline or the one literal) */
static const char *src(struct pg_ctx *c, int qi, int part)
{
    struct qop *q = &c->q[qi];
    if (q->kind == Q_REG && !q->neg)
        return R(q->reg, part, 1);
    if (q->kind == Q_IMM || (q->kind == Q_FIMM && q->w == 4)) {
        int x = (int)(unsigned)((unsigned long long)q->v >> (32 * part));
        if ((x >= -16 && x <= 64) || !c->nlit++) {
            char *b = rbuf[rbi++ & 63];
            sprintf(b, "%d", x);
            return b;
        }
    }
    if (q->kind == Q_FIMM && q->w == 8) {
        int x = (int)(unsigned)((unsigned long long)q->v >> (32 * part));
        if ((x >= -16 && x <= 64) || !c->nlit++) {
            char *b = rbuf[rbi++ & 63];
            sprintf(b, "%d", x);
            return b;
        }
    }
    return R(opv(c, qi, part + 1), part, 1);
}
/* a 64-bit source of a 64-bit (float or shift) instruction: a register pair, or 0 */
static const char *src64(struct pg_ctx *c, int qi)
{
    struct qop *q = &c->q[qi];
    if ((q->kind == Q_IMM || q->kind == Q_FIMM) && !q->v)
        return "0";
    return R2(opv(c, qi, 2));
}

static int dst(struct pg_ctx *c, int qi)
{
    if (c->q[qi].kind != Q_REG)
        pg_fail(c, "line %d: a result that is not a register", cur->line);
    return c->q[qi].reg;
}

/* ---- special registers, addresses ---- */
static void special(struct pg_ctx *c, const char *n, int v, int nd)
{
    int k = n[strlen(n) - 1] - 'x', s;
    if (k < 0 || k > 2)
        k = 0;
    if (!strncmp(n, "%tid.", 5))
        E(c, "v_mov_b32 %s, v%d", R1(v), PG_VTID + k);
    else if (!strncmp(n, "%ctaid.", 7))
        E(c, "v_mov_b32 %s, s%d", R1(v), PG_SWGID + k);
    else if (!strncmp(n, "%ntid.", 6)) {
        s = kload(c, (unsigned)hid(c) + PG_H_NTID + 4 * (unsigned)k, 1);
        E(c, "v_mov_b32 %s, %s", R1(v), SR(s, 1));
    } else if (!strncmp(n, "%nctaid.", 8)) {
        s = kload(c, (unsigned)hid(c) + PG_H_NCTAID + 4 * (unsigned)k, 1);
        E(c, "v_mov_b32 %s, %s", R1(v), SR(s, 1));
    } else if (!strcmp(n, "%laneid"))
        E(c, "v_mbcnt_lo_u32_b32 %s, -1, 0", R1(v));
    else if (!strncmp(n, "%lanemask_", 10)) {
        int t = T(c, 1);
        const char *w = n + 10;
        E(c, "v_mbcnt_lo_u32_b32 %s, -1, 0", R1(t));
        if (!strcmp(w, "eq"))
            E(c, "v_lshlrev_b32 %s, %s, 1", R1(v), R1(t));
        else if (!strcmp(w, "lt"))
            E(c, "v_bfm_b32 %s, %s, 0", R1(v), R1(t));
        else if (!strcmp(w, "le")) {
            E(c, "v_add_nc_u32 %s, 1, %s", R1(t), R1(t));
            E(c, "v_bfm_b32 %s, %s, 0", R1(v), R1(t));
            E(c, "v_cmp_eq_u32 vcc_lo, 32, %s", R1(t));
            E(c, "v_cndmask_b32 %s, %s, -1, vcc_lo", R1(v), R1(v));
        } else if (!strcmp(w, "ge")) {
            E(c, "v_bfm_b32 %s, %s, 0", R1(v), R1(t));
            E(c, "v_not_b32 %s, %s", R1(v), R1(v));
        } else { /* gt */
            E(c, "v_add_nc_u32 %s, 1, %s", R1(t), R1(t));
            E(c, "v_bfm_b32 %s, %s, 0", R1(v), R1(t));
            E(c, "v_cmp_eq_u32 vcc_lo, 32, %s", R1(t));
            E(c, "v_cndmask_b32 %s, %s, -1, vcc_lo", R1(v), R1(v));
            E(c, "v_not_b32 %s, %s", R1(v), R1(v));
        }
    } else if (!strcmp(n, "%warpid")) {
        /* (the warp in the block: the linear thread index / 32) */
        int sx = kload(c, (unsigned)hid(c) + PG_H_NTID, 2), t = T(c, 1);
        E(c, "v_mul_lo_u32 %s, %s, v%d", R1(t), SR(sx + 1, 1), PG_VTID + 2);
        E(c, "v_add_nc_u32 %s, %s, v%d", R1(t), R1(t), PG_VTID + 1);
        E(c, "v_mul_lo_u32 %s, %s, %s", R1(t), SR(sx, 1), R1(t));
        E(c, "v_add_nc_u32 %s, %s, v%d", R1(t), R1(t), PG_VTID);
        E(c, "v_lshrrev_b32 %s, 5, %s", R1(v), R1(t));
    } else if (!strcmp(n, "%nwarpid"))
        E(c, "v_mov_b32 %s, 32", R1(v));
    else if (!strcmp(n, "%smid") || !strcmp(n, "%gridid"))
        E(c, "v_mov_b32 %s, 0", R1(v));
    else if (!strcmp(n, "%nsmid"))
        E(c, "v_mov_b32 %s, 1", R1(v));
    else if (!strncmp(n, "%clock", 6) || !strcmp(n, "%globaltimer") || !strncmp(n, "%globaltimer_", 13)) {
        s = ST(c, 2);
        E(c, "%s %s", strncmp(n, "%clock", 6) ? "s_memrealtime" : "s_memtime", SR(s, 2));
        E(c, "s_waitcnt lgkmcnt(0)");
        if (strncmp(n, "%clock", 6)) { /* (100 MHz: nanoseconds) */
            int s2 = ST(c, 2);
            E(c, "s_mul_i32 %s, %s, 10", SR(s2 + 1, 1), SR(s + 1, 1));
            E(c, "s_mul_hi_u32 %s, %s, 10", SR(s2, 1), SR(s, 1));
            E(c, "s_add_u32 %s, %s, %s", SR(s2 + 1, 1), SR(s2 + 1, 1), SR(s2, 1));
            E(c, "s_mul_i32 %s, %s, 10", SR(s, 1), SR(s, 1));
            E(c, "s_mov_b32 %s, %s", SR(s + 1, 1), SR(s2 + 1, 1));
        }
        E(c, "v_mov_b32 %s, %s", R1(v), SR(s, 1));
        if (nd > 1)
            E(c, "v_mov_b32 %s, %s", R(v, 1, 1), SR(s + 1, 1));
        return;
    } else if (!strcmp(n, "%dynamic_smem_size")) {
        E(c, "v_mov_b32 %s, 0", R1(v)); /* (not kept: rarely asked) */
    } else if (!strcmp(n, "%total_smem_size")) {
        E(c, "v_mov_b32 %s, %d", R1(v), (int)c->lds);
    } else
        pg_fail(c, "line %d: the special register %s", cur->line, n);
    if (nd > 1)
        E(c, "v_mov_b32 %s, 0", R(v, 1, 1));
}

/* the address of a name: shared ones in the shared window (an LDS offset), the rest generic (= global) */
static void symaddr(struct pg_ctx *c, const struct qop *q, int v, int nd)
{
    long long off = q->v;
    switch (q->sk) {
    case SY_GLOBAL:
        if (nd < 2) {
            int t = T(c, 2);
            gaddr(c, q->si, off, t);
            E(c, "v_mov_b32 %s, %s", R1(v), R(t, 0, 1));
        } else
            gaddr(c, q->si, off, v);
        return;
    case SY_SHARED:
        E(c, "v_mov_b32 %s, %d", R1(v), (int)(q->si + off));
        break;
    case SY_DYNSHARED: {
        int s = kload(c, (unsigned)hid(c) + PG_H_DYNLDS, 1);
        E(c, "v_add_nc_u32 %s, %s, %d", R1(v), SR(s, 1), (int)off);
        break;
    }
    case SY_LOCAL:
        if (c->lbase < 0)
            pg_fail(c, "internal: local memory without its base");
        E(c, "v_add_co_u32 %s, vcc_lo, %s, %d", R(v, 0, 1), R(c->lbase, 0, 1), (int)(q->si + off));
        if (nd > 1)
            E(c, "v_add_co_ci_u32 %s, vcc_lo, 0, %s, vcc_lo", R(v, 1, 1), R(c->lbase, 1, 1));
        return;
    case SY_KPARAM: {
        int s = ST(c, 2);
        E(c, "s_add_u32 %s, s0, %d", SR(s, 1), (int)(c->koff[q->si] + off));
        E(c, "s_addc_u32 %s, s1, 0", SR(s + 1, 1));
        E(c, "v_mov_b32 %s, %s", R1(v), SR(s, 1));
        if (nd > 1)
            E(c, "v_mov_b32 %s, %s", R(v, 1, 1), SR(s + 1, 1));
        return;
    }
    default:
        pg_fail(c, "line %d: the address of a .param variable", cur->line);
    }
    if (nd > 1)
        E(c, "v_mov_b32 %s, 0", R(v, 1, 1));
}

/* ---- blocks and masks ---- */
static int masklane(struct pg_ctx *c, int b, char *vreg)
{
    int w = c->t->wave;
    sprintf(vreg, "v%d", PG_VMASK + b / w);
    return b % w;
}
/* M_b |= sgpr x (a lane mask) */
static void addmask(struct pg_ctx *c, int b, const char *x)
{
    char mv[8];
    int l = masklane(c, b, mv);
    E(c, "v_readlane_b32 s7, %s, %d", mv, l);
    E(c, "s_or_b32 s7, s7, %s", x);
    E(c, "v_writelane_b32 %s, s7, %d", mv, l);
}
/* the dispatcher's label of block b (the code that runs the first block from b with lanes waiting) */
static int dlab(struct pg_ctx *c, int b)
{
    return c->nlab + 2 * b;
}
static int blab(struct pg_ctx *c, int b)
{
    return c->nlab + 2 * b + 1;
}

/* ---- memory ---- */
enum { SP_GEN, SP_GLOBAL, SP_SHARED, SP_LOCAL, SP_CONST, SP_PARAM };
static int space(const struct opn *o)
{
    if (has(o, "global"))
        return SP_GLOBAL;
    if (has(o, "shared") || has(o, "shared::cta"))
        return SP_SHARED;
    if (has(o, "local"))
        return SP_LOCAL;
    if (has(o, "const"))
        return SP_CONST;
    if (has(o, "param"))
        return SP_PARAM;
    return SP_GEN;
}

/* an address operand ([...]) as a 64-bit vreg pair plus an offset the instruction can take; for shared memory a
   32-bit vreg. lim: the largest offset the instruction holds (0: none) */
static int maddr(struct pg_ctx *c, int qi, int sp, long long *offp, long lo, long hi)
{
    struct qop *q = &c->q[qi];
    long long off = q->v;
    int v;
    if (sp == SP_SHARED) {
        if (q->reg >= 0)
            v = q->reg;
        else if (q->sk == SY_SHARED || q->sk == SY_DYNSHARED) {
            struct qop s = *q;
            s.v = 0;
            v = T(c, 1);
            symaddr(c, &s, v, 1);
            if (q->sk == SY_SHARED) {
                off += q->si;
                E(c, "v_mov_b32 %s, 0", R1(v));
            }
        } else if (q->sk == SY_NONE) {
            v = T(c, 1);
            E(c, "v_mov_b32 %s, 0", R1(v));
        } else
            pg_fail(c, "line %d: a shared access to a name that is not shared", cur->line);
        if (off < lo || off > hi) {
            int t = T(c, 1);
            E(c, "v_add_nc_u32 %s, %d, %s", R1(t), (int)off, R1(v));
            v = t;
            off = 0;
        }
        *offp = off;
        return v;
    }
    if (q->reg >= 0) {
        v = q->reg;
        if (c->vr[v].nd < 2) { /* (a 32-bit generic address: not seen from mcc) */
            int t = T(c, 2);
            E(c, "v_mov_b32 %s, %s", R(t, 0, 1), R1(v));
            E(c, "v_mov_b32 %s, 0", R(t, 1, 1));
            v = t;
        }
    } else if (q->sk == SY_NONE) {
        v = T(c, 2);
        imm2(c, v, 2, (unsigned long long)off);
        off = 0;
    } else {
        struct qop s = *q;
        s.v = 0;
        v = T(c, 2);
        symaddr(c, &s, v, 2);
    }
    if (off < lo || off > hi) {
        int t = T(c, 2);
        E(c, "v_add_co_u32 %s, vcc_lo, %d, %s", R(t, 0, 1), (int)off, R(v, 0, 1));
        E(c, "v_add_co_ci_u32 %s, vcc_lo, %d, %s, vcc_lo", R(t, 1, 1), (int)(off >> 32), R(v, 1, 1));
        v = t;
        off = 0;
    }
    *offp = off;
    return v;
}

static void waitall(struct pg_ctx *c)
{
    E(c, "s_waitcnt vmcnt(0) lgkmcnt(0)");
    E(c, "s_waitcnt_vscnt null, 0");
}

/* the members of a vector operand (or the one register): vregs and their size in bytes */
static int members(struct pg_ctx *c, int qi, int *v, int esz, int load)
{
    struct qop *q = &c->q[qi];
    int i, n = q->kind == Q_VEC ? q->n : 1;
    for (i = 0; i < n; i++) {
        int mi = q->kind == Q_VEC ? qi + 1 + i : qi;
        if (load) {
            if (c->q[mi].kind != Q_REG)
                v[i] = -1; /* (a "_" sink) */
            else
                v[i] = c->q[mi].reg;
        } else
            v[i] = opv(c, mi, esz > 4 ? 2 : 1);
    }
    return n;
}

static const char *gname(int sp, int load, int bytes, int sign)
{
    static char b[40];
    const char *p = sp == SP_GEN ? "flat" : "global";
    if (load)
        sprintf(b, "%s_load_%s", p, bytes == 1 ? (sign ? "sbyte" : "ubyte") : bytes == 2 ? (sign ? "sshort" : "ushort") : bytes == 4 ? "dword" : bytes == 8 ? "dwordx2" : bytes == 12 ? "dwordx3" : "dwordx4");
    else
        sprintf(b, "%s_store_%s", p, bytes == 1 ? "byte" : bytes == 2 ? "short" : bytes == 4 ? "dword" : bytes == 8 ? "dwordx2" : bytes == 12 ? "dwordx3" : "dwordx4");
    return b;
}
static const char *dname(int load, int bytes, int sign)
{
    static char b[40];
    if (load)
        sprintf(b, "ds_read_%s", bytes == 1 ? (sign ? "i8" : "u8") : bytes == 2 ? (sign ? "i16" : "u16") : bytes == 4 ? "b32" : bytes == 8 ? "b64" : bytes == 12 ? "b96" : "b128");
    else
        sprintf(b, "ds_write_%s", bytes == 1 ? "b8" : bytes == 2 ? "b16" : bytes == 4 ? "b32" : bytes == 8 ? "b64" : bytes == 12 ? "b96" : "b128");
    return b;
}

/* .param variables: dwords of their own registers (vr nd up to 64) */
static void pvar_rw(struct pg_ctx *c, int pv, long long off, int *v, int n, int esz, int load, int sign)
{
    int base = c->pv[pv].vreg, i;
    for (i = 0; i < n; i++) {
        long long o = off + (long long)i * esz;
        int dw = (int)(o / 4), sh = (int)(o % 4) * 8;
        if (o < 0 || o + esz > (long long)(c->pv[pv].size + 3) / 4 * 4)
            pg_fail(c, "line %d: outside a .param variable", cur->line);
        if (v[i] < 0)
            continue;
        if (esz >= 4) {
            int k;
            if (sh)
                pg_fail(c, "line %d: a .param access out of alignment", cur->line);
            for (k = 0; k < esz / 4; k++) {
                if (load)
                    E(c, "v_mov_b32 %s, %s", R(v[i], k, 1), R1(base + dw + k));
                else
                    E(c, "v_mov_b32 %s, %s", R1(base + dw + k), R(v[i], k, 1));
            }
        } else if (load)
            E(c, "%s %s, %s, %d, %d", sign ? "v_bfe_i32" : "v_bfe_u32", R1(v[i]), R1(base + dw), sh, esz * 8);
        else {
            int m = T(c, 1), t = T(c, 1);
            E(c, "v_bfm_b32 %s, %d, %d", R1(m), esz * 8, sh);
            E(c, "v_lshlrev_b32 %s, %d, %s", R1(t), sh, R1(v[i]));
            E(c, "v_bfi_b32 %s, %s, %s, %s", R1(base + dw), R1(m), R1(t), R1(base + dw));
        }
    }
}

/* the kernel's parameters: scalar loads */
static void kparam_load(struct pg_ctx *c, int pi, long long off, int *v, int n, int esz, int sign)
{
    int i;
    for (i = 0; i < n; i++) {
        long long o = (long long)c->koff[pi] + off + (long long)i * esz;
        int k, nd = esz < 4 ? 1 : esz / 4, s;
        if (v[i] < 0)
            continue;
        if (esz >= 4 && !(o & 3)) {
            s = kload(c, (unsigned)o, nd == 3 ? 4 : nd);
            for (k = 0; k < nd; k++)
                E(c, "v_mov_b32 %s, %s", R(v[i], k, 1), SR(s + k, 1));
        } else if (esz < 4 && (o & 3) + esz <= 4) {
            s = kload(c, (unsigned)(o & ~3), 1);
            E(c, "%s %s, %s, %d, %d", sign ? "v_bfe_i32" : "v_bfe_u32", R1(v[i]), SR(s, 1), (int)(o & 3) * 8, esz * 8);
        } else
            pg_fail(c, "line %d: a kernel parameter out of alignment", cur->line);
    }
}

static void ld_st(struct pg_ctx *c, const struct opn *o, int load)
{
    int sp = space(o), vec = has(o, "v2") ? 2 : has(o, "v4") ? 4 : has(o, "v8") ? 8 : 1;
    const char *t = otype(o, 0);
    int esz = tbits(t) / 8, sign = TSIGNED(t), mq = A(c, load ? 1 : 0), dq = A(c, load ? 0 : 1);
    int v[8], n, i, tot, vol = has(o, "volatile") || has(o, "relaxed") || has(o, "acquire") || has(o, "release");
    struct qop *q = &c->q[mq];
    if (esz < 1)
        esz = 1;
    if (q->kind != Q_MEM)
        pg_fail(c, "line %d: %s without an address", cur->line, o->base);
    n = members(c, dq, v, esz, load);
    if (n != vec && !(n == 1 && vec == 1))
        pg_fail(c, "line %d: a vector of another size", cur->line);
    if (q->reg < 0 && q->sk == SY_PVAR) {
        pvar_rw(c, q->si, q->v, v, n, esz, load, sign);
        return;
    }
    if (q->reg < 0 && q->sk == SY_KPARAM && load) {
        kparam_load(c, q->si, q->v, v, n, esz, sign);
        return;
    }
    if (sp == SP_PARAM) /* (through a register: the kernarg segment, generic) */
        sp = SP_GEN;
    if (sp == SP_LOCAL || sp == SP_CONST)
        sp = SP_GLOBAL;
    if (sp == SP_GLOBAL && q->reg < 0 && (q->sk == SY_SHARED || q->sk == SY_DYNSHARED))
        sp = SP_SHARED;
    tot = esz * n;
    if (!load && has(o, "release"))
        waitall(c);
    /* the bytes in one or more accesses of at most 16 */
    {
        int done = 0;
        while (done < tot) {
            int chunk = esz < 4 ? esz : tot - done > 16 ? 16 : tot - done, first = done / esz, cnt = chunk / esz;
            int data = -1, single = cnt == 1 && esz >= 4 && v[first] >= 0;
            long long aoff;
            int a = sp == SP_SHARED ? maddr(c, mq, sp, &aoff, 0, 65535 - done) : sp == SP_GLOBAL ? maddr(c, mq, sp, &aoff, -2048, 2047 - done) : maddr(c, mq, sp, &aoff, 0, 0);
            if (sp == SP_GEN && (aoff || done)) { /* (flat: no offset) */
                int t2 = T(c, 2);
                long long x = aoff + done;
                E(c, "v_add_co_u32 %s, vcc_lo, %d, %s", R(t2, 0, 1), (int)x, R(a, 0, 1));
                E(c, "v_add_co_ci_u32 %s, vcc_lo, %d, %s, vcc_lo", R(t2, 1, 1), (int)(x >> 32), R(a, 1, 1));
                a = t2;
                aoff = 0;
            } else
                aoff += done;
            if (single)
                data = v[first];
            else if (esz < 4) {
                data = v[first];
                if (data < 0 && !load)
                    pg_fail(c, "internal: a store of nothing");
            }
            else {
                data = T(c, chunk / 4);
                if (!load)
                    for (i = 0; i < cnt; i++) {
                        int k;
                        for (k = 0; k < esz / 4; k++)
                            E(c, "v_mov_b32 %s, %s", R(data, i * esz / 4 + k, 1), R(v[first + i], k, 1));
                    }
            }
            if (load && data < 0) { /* (a sink) */
                done += chunk;
                continue;
            }
            if (load && data >= 0 && !single && esz >= 4)
                KILL(c, data);
            if (sp == SP_SHARED) {
                if (load)
                    E(c, "%s %s, %s offset:%d", dname(1, chunk, sign), R(data, 0, chunk < 4 ? 1 : chunk / 4), R1(a), (int)aoff);
                else
                    E(c, "%s %s, %s offset:%d", dname(0, chunk, 0), R1(a), R(data, 0, chunk < 4 ? 1 : chunk / 4), (int)aoff);
            } else {
                const char *mod = vol ? (sp == SP_GEN || sp == SP_GLOBAL ? " glc dlc" : "") : "";
                if (load)
                    E(c, "%s %s, %s%s%s", gname(sp, 1, chunk, sign), R(data, 0, chunk < 4 ? 1 : chunk / 4), R2(a), sp == SP_GEN ? "" : ", off", "");
                else
                    E(c, "%s %s, %s%s", gname(sp, 0, chunk, 0), R2(a), R(data, 0, chunk < 4 ? 1 : chunk / 4), sp == SP_GEN ? "" : ", off");
                if (aoff)
                    c->mi[c->nmi - 1].imm = (int)aoff;
                if (*mod)
                    c->mi[c->nmi - 1].glc = c->mi[c->nmi - 1].dlc = 1;
            }
            if (load) {
                E(c, "s_waitcnt vmcnt(0) lgkmcnt(0)");
                if (!single && esz >= 4)
                    for (i = 0; i < cnt; i++) {
                        int k;
                        if (v[first + i] < 0)
                            continue;
                        for (k = 0; k < esz / 4; k++)
                            E(c, "v_mov_b32 %s, %s", R(v[first + i], k, 1), R(data, i * esz / 4 + k, 1));
                    }
            }
            done += chunk;
        }
    }
    if (load && has(o, "acquire")) {
        E(c, "buffer_gl0_inv");
        E(c, "buffer_gl1_inv");
    }
}

/* ---- integer division ---- */
/* q = n / d, r = n % d, unsigned 32-bit (either may be -1: not wanted) */
static void udiv32(struct pg_ctx *c, const char *n, const char *d, int q, int r)
{
    /* the quotient and remainder in temporaries: q or r may be the register of n or d */
    int t = T(c, 1), z = T(c, 1), qq = T(c, 1), rr = T(c, 1);
    E(c, "v_cvt_f32_u32 %s, %s", R1(t), d);
    E(c, "v_rcp_iflag_f32 %s, %s", R1(t), R1(t));
    E(c, "v_mul_f32 %s, 0x4f7ffffe, %s", R1(t), R1(t));
    E(c, "v_cvt_u32_f32 %s, %s", R1(t), R1(t));
    E(c, "v_sub_nc_u32 %s, 0, %s", R1(z), d);
    E(c, "v_mul_lo_u32 %s, %s, %s", R1(z), R1(z), R1(t));
    E(c, "v_mul_hi_u32 %s, %s, %s", R1(z), R1(t), R1(z));
    E(c, "v_add_nc_u32 %s, %s, %s", R1(t), R1(t), R1(z));
    E(c, "v_mul_hi_u32 %s, %s, %s", R1(qq), n, R1(t));
    E(c, "v_mul_lo_u32 %s, %s, %s", R1(z), R1(qq), d);
    E(c, "v_sub_nc_u32 %s, %s, %s", R1(rr), n, R1(z));
    /* twice: if r >= d, q += 1, r -= d */
    {
        int k;
        for (k = 0; k < 2; k++) {
            E(c, "v_cmp_le_u32 vcc_lo, %s, %s", d, R1(rr));
            E(c, "v_add_nc_u32 %s, 1, %s", R1(t), R1(qq));
            E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R1(qq), R1(qq), R1(t));
            E(c, "v_sub_nc_u32 %s, %s, %s", R1(t), R1(rr), d);
            E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R1(rr), R1(rr), R1(t));
        }
    }
    if (q >= 0)
        E(c, "v_mov_b32 %s, %s", R1(q), R1(qq));
    if (r >= 0)
        E(c, "v_mov_b32 %s, %s", R1(r), R1(rr));
}

static void div32(struct pg_ctx *c, const struct opn *o, int rem)
{
    const char *t = otype(o, 0);
    int d = dst(c, A(c, 0)), a = opv(c, A(c, 1), 1), b = opv(c, A(c, 2), 1);
    if (!TSIGNED(t)) {
        udiv32(c, R1(a), R1(b), rem ? -1 : d, rem ? d : -1);
        return;
    }
    {
        int sa = T(c, 1), sb = T(c, 1), ua = T(c, 1), ub = T(c, 1), res = T(c, 1), sg = T(c, 1);
        E(c, "v_ashrrev_i32 %s, 31, %s", R1(sa), R1(a));
        E(c, "v_ashrrev_i32 %s, 31, %s", R1(sb), R1(b));
        E(c, "v_xor_b32 %s, %s, %s", R1(ua), R1(a), R1(sa));
        E(c, "v_sub_nc_u32 %s, %s, %s", R1(ua), R1(ua), R1(sa));
        E(c, "v_xor_b32 %s, %s, %s", R1(ub), R1(b), R1(sb));
        E(c, "v_sub_nc_u32 %s, %s, %s", R1(ub), R1(ub), R1(sb));
        udiv32(c, R1(ua), R1(ub), rem ? -1 : res, rem ? res : -1);
        if (rem)
            E(c, "v_mov_b32 %s, %s", R1(sg), R1(sa));
        else
            E(c, "v_xor_b32 %s, %s, %s", R1(sg), R1(sa), R1(sb));
        E(c, "v_xor_b32 %s, %s, %s", R1(res), R1(res), R1(sg));
        E(c, "v_sub_nc_u32 %s, %s, %s", R1(d), R1(res), R1(sg));
    }
}

/* a loop of the lowering's own: everything used in it is live through it */
static void loop0(struct pg_ctx *c, int lab)
{
    c->eflag |= MF_LOOP0;
    LAB(c, lab);
    c->eflag &= ~MF_LOOP0;
}
static void loop1(struct pg_ctx *c, const char *fmt, int lab)
{
    char b[64];
    snprintf(b, sizeof b, fmt, lab);
    c->eflag |= MF_LOOP1;
    E(c, "%s", b);
    c->eflag &= ~MF_LOOP1;
}

/* 64-bit unsigned q = n / d, r = n % d: restoring division, 64 steps (correct first) */
static void udiv64(struct pg_ctx *c, int n, int d, int q, int r)
{
    int qq = T(c, 2), rr = T(c, 2), t = T(c, 2), lab = newlab(c);
    E(c, "v_mov_b32 %s, %s", R(qq, 0, 1), R(n, 0, 1));
    E(c, "v_mov_b32 %s, %s", R(qq, 1, 1), R(n, 1, 1));
    E(c, "v_mov_b32 %s, 0", R(rr, 0, 1));
    E(c, "v_mov_b32 %s, 0", R(rr, 1, 1));
    E(c, "s_mov_b32 s38, 64");
    loop0(c, lab);
    /* r = r << 1 | q >> 63; q <<= 1 */
    E(c, "v_lshlrev_b64 %s, 1, %s", R2(rr), R2(rr));
    E(c, "v_lshrrev_b32 %s, 31, %s", R(t, 0, 1), R(qq, 1, 1));
    E(c, "v_or_b32 %s, %s, %s", R(rr, 0, 1), R(rr, 0, 1), R(t, 0, 1));
    E(c, "v_lshlrev_b64 %s, 1, %s", R2(qq), R2(qq));
    /* if r >= d: r -= d, q |= 1 */
    E(c, "v_sub_co_u32 %s, vcc_lo, %s, %s", R(t, 0, 1), R(rr, 0, 1), R(d, 0, 1));
    E(c, "v_sub_co_ci_u32 %s, vcc_lo, %s, %s, vcc_lo", R(t, 1, 1), R(rr, 1, 1), R(d, 1, 1));
    E(c, "v_cmp_le_u64 vcc_lo, %s, %s", R2(d), R2(rr));
    E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R(rr, 0, 1), R(rr, 0, 1), R(t, 0, 1));
    E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R(rr, 1, 1), R(rr, 1, 1), R(t, 1, 1));
    E(c, "v_cndmask_b32 %s, 0, 1, vcc_lo", R(t, 0, 1));
    E(c, "v_or_b32 %s, %s, %s", R(qq, 0, 1), R(qq, 0, 1), R(t, 0, 1));
    E(c, "s_sub_u32 s38, s38, 1");
    E(c, "s_cmp_lg_u32 s38, 0");
    loop1(c, "s_cbranch_scc1 L%d", lab);
    if (q >= 0) {
        E(c, "v_mov_b32 %s, %s", R(q, 0, 1), R(qq, 0, 1));
        E(c, "v_mov_b32 %s, %s", R(q, 1, 1), R(qq, 1, 1));
    }
    if (r >= 0) {
        E(c, "v_mov_b32 %s, %s", R(r, 0, 1), R(rr, 0, 1));
        E(c, "v_mov_b32 %s, %s", R(r, 1, 1), R(rr, 1, 1));
    }
}

static void neg64(struct pg_ctx *c, int d, int a)
{
    E(c, "v_sub_co_u32 %s, vcc_lo, 0, %s", R(d, 0, 1), R(a, 0, 1));
    E(c, "v_sub_co_ci_u32 %s, vcc_lo, 0, %s, vcc_lo", R(d, 1, 1), R(a, 1, 1));
}

static void div64(struct pg_ctx *c, const struct opn *o, int rem)
{
    const char *t = otype(o, 0);
    int d = dst(c, A(c, 0)), a = opv(c, A(c, 1), 2), b = opv(c, A(c, 2), 2);
    if (!TSIGNED(t)) {
        udiv64(c, a, b, rem ? -1 : d, rem ? d : -1);
        return;
    }
    {
        int ua = T(c, 2), ub = T(c, 2), res = T(c, 2), sa = T(c, 1), sb = T(c, 1), sg = T(c, 1), nr = T(c, 2);
        E(c, "v_ashrrev_i32 %s, 31, %s", R1(sa), R(a, 1, 1));
        E(c, "v_ashrrev_i32 %s, 31, %s", R1(sb), R(b, 1, 1));
        neg64(c, ua, a);
        E(c, "v_cmp_ne_u32 vcc_lo, 0, %s", R1(sa));
        E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R(ua, 0, 1), R(a, 0, 1), R(ua, 0, 1));
        E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R(ua, 1, 1), R(a, 1, 1), R(ua, 1, 1));
        neg64(c, ub, b);
        E(c, "v_cmp_ne_u32 vcc_lo, 0, %s", R1(sb));
        E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R(ub, 0, 1), R(b, 0, 1), R(ub, 0, 1));
        E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R(ub, 1, 1), R(b, 1, 1), R(ub, 1, 1));
        udiv64(c, ua, ub, rem ? -1 : res, rem ? res : -1);
        if (rem)
            E(c, "v_mov_b32 %s, %s", R1(sg), R1(sa));
        else
            E(c, "v_xor_b32 %s, %s, %s", R1(sg), R1(sa), R1(sb));
        neg64(c, nr, res);
        E(c, "v_cmp_ne_u32 vcc_lo, 0, %s", R1(sg));
        E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R(d, 0, 1), R(res, 0, 1), R(nr, 0, 1));
        E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R(d, 1, 1), R(res, 1, 1), R(nr, 1, 1));
    }
}

/* ---- floating point sequences ---- */
static void fdiv32(struct pg_ctx *c, const char *a, const char *b, int d)
{
    int den = T(c, 1), num = T(c, 1), r = T(c, 1), e = T(c, 1), q = T(c, 1);
    E(c, "v_div_scale_f32 %s, s7, %s, %s, %s", R1(den), b, b, a);
    E(c, "v_div_scale_f32 %s, vcc_lo, %s, %s, %s", R1(num), a, b, a);
    E(c, "v_rcp_f32 %s, %s", R1(r), R1(den));
    E(c, "v_fma_f32 %s, -%s, %s, 1.0", R1(e), R1(den), R1(r));
    E(c, "v_fma_f32 %s, %s, %s, %s", R1(r), R1(e), R1(r), R1(r));
    E(c, "v_mul_f32 %s, %s, %s", R1(q), R1(num), R1(r));
    E(c, "v_fma_f32 %s, -%s, %s, %s", R1(e), R1(den), R1(q), R1(num));
    E(c, "v_fma_f32 %s, %s, %s, %s", R1(q), R1(e), R1(r), R1(q));
    E(c, "v_fma_f32 %s, -%s, %s, %s", R1(e), R1(den), R1(q), R1(num));
    E(c, "s_nop 4");
    E(c, "v_div_fmas_f32 %s, %s, %s, %s", R1(q), R1(e), R1(r), R1(q));
    E(c, "v_div_fixup_f32 %s, %s, %s, %s", R1(d), R1(q), b, a);
}

static void fdiv64(struct pg_ctx *c, const char *a, const char *b, int d)
{
    int den = T(c, 2), num = T(c, 2), r = T(c, 2), e = T(c, 2), q = T(c, 2);
    E(c, "v_div_scale_f64 %s, s7, %s, %s, %s", R2(den), b, b, a);
    E(c, "v_div_scale_f64 %s, vcc_lo, %s, %s, %s", R2(num), a, b, a);
    E(c, "v_rcp_f64 %s, %s", R2(r), R2(den));
    E(c, "v_fma_f64 %s, -%s, %s, 1.0", R2(e), R2(den), R2(r));
    E(c, "v_fma_f64 %s, %s, %s, %s", R2(r), R2(r), R2(e), R2(r));
    E(c, "v_fma_f64 %s, -%s, %s, 1.0", R2(e), R2(den), R2(r));
    E(c, "v_fma_f64 %s, %s, %s, %s", R2(r), R2(r), R2(e), R2(r));
    E(c, "v_mul_f64 %s, %s, %s", R2(q), R2(num), R2(r));
    E(c, "v_fma_f64 %s, -%s, %s, %s", R2(e), R2(den), R2(q), R2(num));
    E(c, "s_nop 4");
    E(c, "v_div_fmas_f64 %s, %s, %s, %s", R2(q), R2(e), R2(r), R2(q));
    E(c, "v_div_fixup_f64 %s, %s, %s, %s", R2(d), R2(q), b, a);
}

/* correctly rounded sqrt (LLVM's sequences) */
static void fsqrt32(struct pg_ctx *c, const char *a, int d)
{
    int x = T(c, 1), s = T(c, 1), sp = T(c, 1), sn = T(c, 1), rp = T(c, 1), rn = T(c, 1), sc = T(c, 1);
    E(c, "v_cmp_gt_f32 vcc_lo, 0x0f800000, %s", a); /* x < 2^-96: scaled by 2^32 */
    E(c, "v_cndmask_b32 %s, 0, 1, vcc_lo", R1(sc));
    E(c, "v_mul_f32 %s, 0x4f800000, %s", R1(x), a);
    E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R1(x), a, R1(x));
    E(c, "v_sqrt_f32 %s, %s", R1(s), R1(x));
    E(c, "v_add_nc_u32 %s, -1, %s", R1(sp), R1(s));
    E(c, "v_add_nc_u32 %s, 1, %s", R1(sn), R1(s));
    E(c, "v_fma_f32 %s, -%s, %s, %s", R1(rp), R1(sp), R1(s), R1(x));
    E(c, "v_fma_f32 %s, -%s, %s, %s", R1(rn), R1(sn), R1(s), R1(x));
    E(c, "v_cmp_ge_f32 vcc_lo, 0, %s", R1(rp));
    E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R1(s), R1(s), R1(sp));
    E(c, "v_cmp_lt_f32 vcc_lo, 0, %s", R1(rn));
    E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R1(s), R1(s), R1(sn));
    E(c, "v_mul_f32 %s, 0x37800000, %s", R1(sp), R1(s)); /* 2^-16 */
    E(c, "v_cmp_ne_u32 vcc_lo, 0, %s", R1(sc));
    E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R1(s), R1(s), R1(sp));
    E(c, "v_cmp_class_f32 vcc_lo, %s, 0x260", R1(x)); /* +-0, +inf */
    E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R1(d), R1(s), R1(x));
}

static void fsqrt64(struct pg_ctx *c, const char *a, int d)
{
    int x = T(c, 2), g = T(c, 2), h = T(c, 2), s = T(c, 2), r = T(c, 2), sc = T(c, 1), k = T(c, 1);
    E(c, "v_mov_b32 %s, 0", R(x, 0, 1));
    E(c, "v_mov_b32 %s, 0x10000000", R(x, 1, 1)); /* 2^-767 */
    E(c, "v_cmp_gt_f64 vcc_lo, %s, %s", R2(x), a);
    E(c, "v_cndmask_b32 %s, 0, 0x100, vcc_lo", R1(k));
    E(c, "v_cndmask_b32 %s, 0, 0xffffff80, vcc_lo", R1(sc));
    E(c, "v_ldexp_f64 %s, %s, %s", R2(x), a, R1(k));
    E(c, "v_rsq_f64 %s, %s", R2(g), R2(x));
    E(c, "v_mul_f64 %s, %s, %s", R2(s), R2(x), R2(g));
    E(c, "v_mul_f64 %s, 0.5, %s", R2(h), R2(g));
    E(c, "v_fma_f64 %s, -%s, %s, 0.5", R2(r), R2(h), R2(s));
    E(c, "v_fma_f64 %s, %s, %s, %s", R2(s), R2(s), R2(r), R2(s));
    E(c, "v_fma_f64 %s, %s, %s, %s", R2(h), R2(h), R2(r), R2(h));
    E(c, "v_fma_f64 %s, -%s, %s, %s", R2(r), R2(s), R2(s), R2(x));
    E(c, "v_fma_f64 %s, %s, %s, %s", R2(s), R2(r), R2(h), R2(s));
    E(c, "v_fma_f64 %s, -%s, %s, %s", R2(r), R2(s), R2(s), R2(x));
    E(c, "v_fma_f64 %s, %s, %s, %s", R2(s), R2(r), R2(h), R2(s));
    E(c, "v_ldexp_f64 %s, %s, %s", R2(s), R2(s), R1(sc));
    E(c, "v_cmp_class_f64 vcc_lo, %s, 0x260", R2(x));
    E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R(d, 0, 1), R(s, 0, 1), R(x, 0, 1));
    E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R(d, 1, 1), R(s, 1, 1), R(x, 1, 1));
}

/* ---- comparisons ---- */
static const char *cmpname(const char *cmp, const char *t, char *b)
{
    int fl = TFLOAT(t), sg = TSIGNED(t), bits = tbits(t);
    const char *r = 0;
    char ty[16];
    if (fl)
        sprintf(ty, "f%d", bits == 16 ? 16 : bits);
    else
        sprintf(ty, "%c%d", sg ? 'i' : 'u', bits < 32 ? 32 : bits);
    if (fl) {
        static const char *m[][2] = {{"eq", "eq"}, {"ne", "lg"}, {"lt", "lt"}, {"le", "le"}, {"gt", "gt"}, {"ge", "ge"}, {"equ", "nlg"}, {"neu", "neq"},
                                     {"ltu", "nge"}, {"leu", "ngt"}, {"gtu", "nle"}, {"geu", "nlt"}, {"num", "o"}, {"nan", "u"}, {0, 0}};
        int i;
        for (i = 0; m[i][0]; i++)
            if (!strcmp(m[i][0], cmp))
                r = m[i][1];
    } else {
        if (!strcmp(cmp, "lo"))
            r = "lt", ty[0] = 'u';
        else if (!strcmp(cmp, "ls"))
            r = "le", ty[0] = 'u';
        else if (!strcmp(cmp, "hi"))
            r = "gt", ty[0] = 'u';
        else if (!strcmp(cmp, "hs"))
            r = "ge", ty[0] = 'u';
        else if (!strcmp(cmp, "eq") || !strcmp(cmp, "ne") || !strcmp(cmp, "lt") || !strcmp(cmp, "le") || !strcmp(cmp, "gt") || !strcmp(cmp, "ge"))
            r = cmp;
    }
    if (!r)
        return 0;
    sprintf(b, "v_cmp_%s_%s", r, ty);
    return b;
}

/* a 16- or 8-bit integer operand widened to 32 bits */
static const char *wide(struct pg_ctx *c, int qi, const char *t)
{
    int bits = tbits(t);
    struct qop *q = &c->q[qi];
    if (bits >= 32 || TFLOAT(t))
        return src(c, qi, 0);
    if (q->kind == Q_IMM) {
        char *b = rbuf[rbi++ & 63];
        long long x = q->v & ((1ll << bits) - 1);
        if (TSIGNED(t) && (x >> (bits - 1)))
            x -= 1ll << bits;
        sprintf(b, "%d", (int)x);
        return b;
    }
    {
        int v = opv(c, qi, 1), w = T(c, 1);
        E(c, "%s %s, %s, 0, %d", TSIGNED(t) ? "v_bfe_i32" : "v_bfe_u32", R1(w), R1(v), bits);
        return R1(w);
    }
}

/* vcc_lo = a CMP b */
static void compare(struct pg_ctx *c, const char *cmp, const char *t, int qa, int qb)
{
    char b[40];
    const char *nm = cmpname(cmp, t, b);
    int bits = tbits(t);
    if (!nm)
        pg_fail(c, "line %d: the comparison %s.%s", cur->line, cmp, t);
    if (bits == 64)
        E(c, "%s vcc_lo, %s, %s", nm, src64(c, qa), src64(c, qb));
    else if (bits == 16 && TFLOAT(t))
        E(c, "%s vcc_lo, %s, %s", nm, src(c, qa, 0), src(c, qb, 0));
    else {
        const char *x = wide(c, qa, t), *y = wide(c, qb, t);
        E(c, "%s vcc_lo, %s, %s", nm, x, y);
    }
}

/* vcc_lo = the predicate operand (a vreg of 0/1, or !) */
static void predvcc(struct pg_ctx *c, int qi)
{
    struct qop *q = &c->q[qi];
    if (q->kind == Q_IMM) {
        E(c, "s_mov_b32 vcc_lo, %d", q->v ? -1 : 0);
        E(c, "s_and_b32 vcc_lo, vcc_lo, exec_lo");
        return;
    }
    E(c, "v_cmp_%s_u32 vcc_lo, 0, %s", q->neg ? "eq" : "ne", R1(q->reg));
}

/* ---- the statements ---- */
static void unsupported(struct pg_ctx *c, const char *op)
{
    pg_fail(c, "line %d: %s is not done yet", cur->line, op);
}

static void lower_mov(struct pg_ctx *c, const struct opn *o)
{
    int qd = A(c, 0), qs = A(c, 1), i;
    struct qop *d = &c->q[qd], *s = &c->q[qs];
    const char *t = otype(o, 0);
    if (d->kind == Q_VEC) { /* unpack */
        int sv = opv(c, qs, tbits(t) > 32 ? 2 : 1), mb = d->n == 0 ? 32 : tbits(t) / d->n;
        for (i = 0; i < d->n; i++) {
            struct qop *m = &c->q[qd + 1 + i];
            if (m->kind != Q_REG)
                continue;
            if (mb == 32)
                E(c, "v_mov_b32 %s, %s", R1(m->reg), R(sv, i, 1));
            else if (mb == 16)
                E(c, "v_bfe_u32 %s, %s, %d, 16", R1(m->reg), R(sv, i / 2, 1), (i % 2) * 16);
            else if (mb == 8)
                E(c, "v_bfe_u32 %s, %s, %d, 8", R1(m->reg), R(sv, i / 4, 1), (i % 4) * 8);
            else
                unsupported(c, "mov of such a vector");
        }
        return;
    }
    if (s->kind == Q_VEC) { /* pack */
        int dv = dst(c, qd), mb = tbits(t) / s->n;
        if (mb == 32) {
            for (i = 0; i < s->n; i++)
                E(c, "v_mov_b32 %s, %s", R(dv, i, 1), src(c, qs + 1 + i, 0));
        } else if (mb == 16) {
            for (i = 0; i < s->n; i += 2) {
                int lo = T(c, 1);
                E(c, "v_and_b32 %s, 0xffff, %s", R1(lo), src(c, qs + 1 + i, 0));
                E(c, "v_lshl_or_b32 %s, %s, 16, %s", R(dv, i / 2, 1), src(c, qs + 2 + i, 0), R1(lo));
            }
        } else if (mb == 8) {
            int acc = T(c, 1), k;
            for (k = 0; k < s->n; k++) {
                int b = T(c, 1);
                E(c, "v_and_b32 %s, 0xff, %s", R1(b), src(c, qs + 1 + k, 0));
                if (k % 4 == 0)
                    E(c, "v_mov_b32 %s, %s", R1(acc), R1(b));
                else
                    E(c, "v_lshl_or_b32 %s, %s, %d, %s", R1(acc), R1(b), (k % 4) * 8, R1(acc));
                if (k % 4 == 3 || k == s->n - 1)
                    E(c, "v_mov_b32 %s, %s", R(dv, k / 4, 1), R1(acc));
            }
        } else
            unsupported(c, "mov of such a vector");
        return;
    }
    {
        int dv = dst(c, qd), nd = c->vr[dv].nd;
        if (s->kind == Q_SREG) {
            special(c, s->s, dv, nd);
            return;
        }
        if (s->kind == Q_SYM) {
            symaddr(c, s, dv, nd);
            return;
        }
        if (s->kind == Q_REG && s->neg) {
            E(c, "v_xor_b32 %s, 1, %s", R1(dv), R1(s->reg));
            return;
        }
        if (s->kind == Q_REG && c->vr[s->reg].nd < nd) { /* (cvt-like: wider) */
            E(c, "v_mov_b32 %s, %s", R(dv, 0, 1), R1(s->reg));
            for (i = 1; i < nd; i++)
                E(c, "v_mov_b32 %s, 0", R(dv, i, 1));
            return;
        }
        for (i = 0; i < nd; i++)
            E(c, "v_mov_b32 %s, %s", R(dv, i, 1), src(c, qs, i));
    }
}

/* dst = op a, b for 32 bits; rev: the machine's operands the other way */
static void bin(struct pg_ctx *c, const char *ins, int rev)
{
    int d = dst(c, A(c, 0));
    const char *a = src(c, A(c, 1), 0), *b = src(c, A(c, 2), 0);
    E(c, "%s %s, %s, %s", ins, R1(d), rev ? b : a, rev ? a : b);
}

static void logic(struct pg_ctx *c, const char *ins, const char *t)
{
    int d = dst(c, A(c, 0)), nd = tbits(t) == 64 ? 2 : 1, k;
    for (k = 0; k < nd; k++) {
        const char *a = src(c, A(c, 1), k), *b = src(c, A(c, 2), k);
        E(c, "%s %s, %s, %s", ins, R(d, k, 1), a, b);
    }
}

static void shift(struct pg_ctx *c, const char *base, const char *t)
{
    int d = dst(c, A(c, 0)), bits = tbits(t), qa = A(c, 1), qb = A(c, 2);
    int right = !strcmp(base, "shr"), sg = right && TSIGNED(t);
    struct qop *b = &c->q[qb];
    if (bits <= 32) {
        const char *ins = !right ? "v_lshlrev_b32" : sg ? "v_ashrrev_i32" : "v_lshrrev_b32";
        int a;
        if (bits < 32 && right) { /* (the value widened first) */
            const char *w = wide(c, qa, t);
            int x = T(c, 1);
            E(c, "v_mov_b32 %s, %s", R1(x), w);
            a = x;
        } else
            a = opv(c, qa, 1);
        if (b->kind == Q_IMM) {
            long long n = b->v;
            if (n >= bits) {
                if (sg)
                    E(c, "v_ashrrev_i32 %s, 31, %s", R1(d), R1(a));
                else
                    E(c, "v_mov_b32 %s, 0", R1(d));
            } else
                E(c, "%s %s, %d, %s", ins, R1(d), (int)n, R1(a));
            return;
        }
        {
            int r = T(c, 1), n = opv(c, qb, 1);
            E(c, "%s %s, %s, %s", ins, R1(r), R1(n), R1(a));
            E(c, "v_cmp_gt_u32 vcc_lo, %d, %s", bits, R1(n));
            if (sg) {
                int f = T(c, 1);
                E(c, "v_ashrrev_i32 %s, 31, %s", R1(f), R1(a));
                E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R1(d), R1(f), R1(r));
            } else
                E(c, "v_cndmask_b32 %s, 0, %s, vcc_lo", R1(d), R1(r));
        }
        return;
    }
    {
        const char *ins = !right ? "v_lshlrev_b64" : sg ? "v_ashrrev_i64" : "v_lshrrev_b64";
        int a = opv(c, qa, 2);
        if (b->kind == Q_IMM) {
            long long n = b->v;
            if (n >= 64) {
                if (sg) {
                    E(c, "v_ashrrev_i32 %s, 31, %s", R(d, 0, 1), R(a, 1, 1));
                    E(c, "v_mov_b32 %s, %s", R(d, 1, 1), R(d, 0, 1));
                } else
                    imm2(c, d, 2, 0);
            } else
                E(c, "%s %s, %d, %s", ins, R2(d), (int)n, R2(a));
            return;
        }
        {
            int r = T(c, 2), n = opv(c, qb, 1), f = T(c, 1);
            E(c, "%s %s, %s, %s", ins, R2(r), R1(n), R2(a));
            E(c, "v_cmp_gt_u32 vcc_lo, 64, %s", R1(n));
            if (sg)
                E(c, "v_ashrrev_i32 %s, 31, %s", R1(f), R(a, 1, 1));
            else
                E(c, "v_mov_b32 %s, 0", R1(f));
            E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R(d, 0, 1), R1(f), R(r, 0, 1));
            E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R(d, 1, 1), R1(f), R(r, 1, 1));
        }
    }
}

static void add64(struct pg_ctx *c, int d, const char *a0, const char *a1, const char *b0, const char *b1, int sub)
{
    E(c, "%s %s, vcc_lo, %s, %s", sub ? "v_sub_co_u32" : "v_add_co_u32", R(d, 0, 1), a0, b0);
    E(c, "%s %s, vcc_lo, %s, %s, vcc_lo", sub ? "v_sub_co_ci_u32" : "v_add_co_ci_u32", R(d, 1, 1), a1, b1);
}

static void lower_arith(struct pg_ctx *c, const struct opn *o)
{
    const char *base = o->base, *t = otype(o, 0);
    int bits = tbits(t), fl = TFLOAT(t), d;
    int sat = has(o, "sat");
    if (!strcmp(base, "add") || !strcmp(base, "sub")) {
        int sub = base[0] == 's';
        if (has(o, "cc") || !strcmp(base, "addc") || !strcmp(base, "subc"))
            unsupported(c, o->buf);
        if (fl) {
            d = dst(c, A(c, 0));
            if (!strcmp(t, "f16x2") || !strcmp(t, "bf16x2")) {
                if (t[0] == 'b')
                    unsupported(c, o->buf);
                if (sub)
                    E(c, "v_pk_add_f16 %s, %s, %s neg_lo:[0,1] neg_hi:[0,1]%s", R1(d), src(c, A(c, 1), 0), src(c, A(c, 2), 0), sat ? " clamp" : "");
                else
                    E(c, "v_pk_add_f16 %s, %s, %s%s", R1(d), src(c, A(c, 1), 0), src(c, A(c, 2), 0), sat ? " clamp" : "");
            } else if (bits == 16) {
                if (t[0] == 'b')
                    unsupported(c, o->buf);
                E(c, "%s %s, %s, %s%s", sub ? "v_sub_f16" : "v_add_f16", R1(d), src(c, A(c, 1), 0), src(c, A(c, 2), 0), sat ? " clamp" : "");
            } else if (bits == 32)
                E(c, "%s %s, %s, %s%s", sub ? "v_sub_f32" : "v_add_f32", R1(d), src(c, A(c, 1), 0), src(c, A(c, 2), 0), sat ? " clamp" : "");
            else
                E(c, "v_add_f64 %s, %s, %s%s", R2(d), src64(c, A(c, 1)), sub ? "-" : "", src64(c, A(c, 2)));
            return;
        }
        d = dst(c, A(c, 0));
        if (bits == 64) {
            const char *a0 = src(c, A(c, 1), 0), *b0 = src(c, A(c, 2), 0);
            int a = opv(c, A(c, 1), 2), b = opv(c, A(c, 2), 2);
            (void)a0;
            (void)b0;
            add64(c, d, R(a, 0, 1), R(a, 1, 1), R(b, 0, 1), R(b, 1, 1), sub);
            return;
        }
        if (sat) { /* add.sat.s32 */
            int a = opv(c, A(c, 1), 1), b = opv(c, A(c, 2), 1), r = T(c, 1);
            E(c, "%s %s, %s, %s clamp", sub ? "v_sub_nc_i32" : "v_add_nc_i32", R1(r), R1(a), R1(b));
            unsupported(c, o->buf);
        }
        bin(c, sub ? "v_sub_nc_u32" : "v_add_nc_u32", 0);
        return;
    }
    if (!strcmp(base, "mul")) {
        d = dst(c, A(c, 0));
        if (fl) {
            if (!strcmp(t, "f16x2"))
                E(c, "v_pk_mul_f16 %s, %s, %s%s", R1(d), src(c, A(c, 1), 0), src(c, A(c, 2), 0), sat ? " clamp" : "");
            else if (bits == 16 && t[0] == 'f')
                E(c, "v_mul_f16 %s, %s, %s%s", R1(d), src(c, A(c, 1), 0), src(c, A(c, 2), 0), sat ? " clamp" : "");
            else if (bits == 32)
                E(c, "v_mul_f32 %s, %s, %s%s", R1(d), src(c, A(c, 1), 0), src(c, A(c, 2), 0), sat ? " clamp" : "");
            else if (bits == 64)
                E(c, "v_mul_f64 %s, %s, %s", R2(d), src64(c, A(c, 1)), src64(c, A(c, 2)));
            else
                unsupported(c, o->buf);
            return;
        }
        if (has(o, "wide")) {
            if (bits == 32)
                E(c, "%s %s, null, %s, %s, 0", TSIGNED(t) ? "v_mad_i64_i32" : "v_mad_u64_u32", R2(d), src(c, A(c, 1), 0), src(c, A(c, 2), 0));
            else if (bits == 16) {
                const char *a = wide(c, A(c, 1), t), *b = wide(c, A(c, 2), t);
                E(c, "v_mul_lo_u32 %s, %s, %s", R1(d), a, b);
            } else
                unsupported(c, o->buf);
            return;
        }
        if (bits == 64) {
            int a = opv(c, A(c, 1), 2), b = opv(c, A(c, 2), 2), x = T(c, 1), y = T(c, 1), r = T(c, 2);
            if (has(o, "hi")) {
                /* the high 64 bits of the 128-bit product */
                int p0 = T(c, 2), p1 = T(c, 2), p2 = T(c, 2), p3 = T(c, 2), mid = T(c, 2), cr = T(c, 1);
                E(c, "v_mad_u64_u32 %s, null, %s, %s, 0", R2(p0), R(a, 0, 1), R(b, 0, 1));
                E(c, "v_mad_u64_u32 %s, null, %s, %s, 0", R2(p1), R(a, 1, 1), R(b, 0, 1));
                E(c, "v_mad_u64_u32 %s, null, %s, %s, 0", R2(p2), R(a, 0, 1), R(b, 1, 1));
                E(c, "v_mad_u64_u32 %s, null, %s, %s, 0", R2(p3), R(a, 1, 1), R(b, 1, 1));
                /* mid = p0.hi + p1.lo + p2.lo (with its carries into cr) */
                E(c, "v_add_co_u32 %s, vcc_lo, %s, %s", R(mid, 0, 1), R(p0, 1, 1), R(p1, 0, 1));
                E(c, "v_add_co_ci_u32 %s, vcc_lo, 0, 0, vcc_lo", R1(cr));
                E(c, "v_add_co_u32 %s, vcc_lo, %s, %s", R(mid, 0, 1), R(mid, 0, 1), R(p2, 0, 1));
                E(c, "v_add_co_ci_u32 %s, vcc_lo, 0, %s, vcc_lo", R1(cr), R1(cr));
                /* hi = p3 + p1.hi + p2.hi + cr */
                E(c, "v_add_co_u32 %s, vcc_lo, %s, %s", R(r, 0, 1), R(p3, 0, 1), R(p1, 1, 1));
                E(c, "v_add_co_ci_u32 %s, vcc_lo, 0, %s, vcc_lo", R(r, 1, 1), R(p3, 1, 1));
                E(c, "v_add_co_u32 %s, vcc_lo, %s, %s", R(r, 0, 1), R(r, 0, 1), R(p2, 1, 1));
                E(c, "v_add_co_ci_u32 %s, vcc_lo, 0, %s, vcc_lo", R(r, 1, 1), R(r, 1, 1));
                E(c, "v_add_co_u32 %s, vcc_lo, %s, %s", R(r, 0, 1), R(r, 0, 1), R1(cr));
                E(c, "v_add_co_ci_u32 %s, vcc_lo, 0, %s, vcc_lo", R(r, 1, 1), R(r, 1, 1));
                if (TSIGNED(t)) { /* hi -= (a < 0 ? b : 0) + (b < 0 ? a : 0) */
                    int m = T(c, 2);
                    E(c, "v_ashrrev_i32 %s, 31, %s", R1(x), R(a, 1, 1));
                    E(c, "v_and_b32 %s, %s, %s", R(m, 0, 1), R1(x), R(b, 0, 1));
                    E(c, "v_and_b32 %s, %s, %s", R(m, 1, 1), R1(x), R(b, 1, 1));
                    add64(c, r, R(r, 0, 1), R(r, 1, 1), R(m, 0, 1), R(m, 1, 1), 1);
                    E(c, "v_ashrrev_i32 %s, 31, %s", R1(x), R(b, 1, 1));
                    E(c, "v_and_b32 %s, %s, %s", R(m, 0, 1), R1(x), R(a, 0, 1));
                    E(c, "v_and_b32 %s, %s, %s", R(m, 1, 1), R1(x), R(a, 1, 1));
                    add64(c, r, R(r, 0, 1), R(r, 1, 1), R(m, 0, 1), R(m, 1, 1), 1);
                }
                E(c, "v_mov_b32 %s, %s", R(d, 0, 1), R(r, 0, 1));
                E(c, "v_mov_b32 %s, %s", R(d, 1, 1), R(r, 1, 1));
                return;
            }
            E(c, "v_mad_u64_u32 %s, null, %s, %s, 0", R2(r), R(a, 0, 1), R(b, 0, 1));
            E(c, "v_mul_lo_u32 %s, %s, %s", R1(x), R(a, 0, 1), R(b, 1, 1));
            E(c, "v_mul_lo_u32 %s, %s, %s", R1(y), R(a, 1, 1), R(b, 0, 1));
            E(c, "v_add3_u32 %s, %s, %s, %s", R(d, 1, 1), R(r, 1, 1), R1(x), R1(y));
            E(c, "v_mov_b32 %s, %s", R(d, 0, 1), R(r, 0, 1));
            return;
        }
        if (has(o, "hi")) {
            if (bits == 32)
                bin(c, TSIGNED(t) ? "v_mul_hi_i32" : "v_mul_hi_u32", 0);
            else {
                const char *a = wide(c, A(c, 1), t), *b = wide(c, A(c, 2), t);
                int r = T(c, 1);
                E(c, "v_mul_lo_u32 %s, %s, %s", R1(r), a, b);
                E(c, "v_lshrrev_b32 %s, 16, %s", R1(d), R1(r));
            }
            return;
        }
        bin(c, "v_mul_lo_u32", 0);
        return;
    }
    if (!strcmp(base, "mul24") || !strcmp(base, "mad24")) {
        d = dst(c, A(c, 0));
        if (has(o, "hi"))
            unsupported(c, o->buf);
        {
            const char *a = src(c, A(c, 1), 0), *b = src(c, A(c, 2), 0);
            if (base[1] == 'u')
                E(c, "%s %s, %s, %s", TSIGNED(t) ? "v_mul_i32_i24" : "v_mul_u32_u24", R1(d), a, b);
            else
                E(c, "%s %s, %s, %s, %s", TSIGNED(t) ? "v_mad_i32_i24" : "v_mad_u32_u24", R1(d), a, b, src(c, A(c, 3), 0));
        }
        return;
    }
    if (!strcmp(base, "mad") || !strcmp(base, "fma")) {
        d = dst(c, A(c, 0));
        if (fl) {
            if (!strcmp(t, "f16x2"))
                E(c, "v_pk_fma_f16 %s, %s, %s, %s%s", R1(d), src(c, A(c, 1), 0), src(c, A(c, 2), 0), src(c, A(c, 3), 0), sat ? " clamp" : "");
            else if (bits == 16 && t[0] == 'f')
                E(c, "v_fma_f16 %s, %s, %s, %s%s", R1(d), src(c, A(c, 1), 0), src(c, A(c, 2), 0), src(c, A(c, 3), 0), sat ? " clamp" : "");
            else if (bits == 32)
                E(c, "v_fma_f32 %s, %s, %s, %s%s", R1(d), src(c, A(c, 1), 0), src(c, A(c, 2), 0), src(c, A(c, 3), 0), sat ? " clamp" : "");
            else if (bits == 64)
                E(c, "v_fma_f64 %s, %s, %s, %s", R2(d), src64(c, A(c, 1)), src64(c, A(c, 2)), src64(c, A(c, 3)));
            else
                unsupported(c, o->buf);
            return;
        }
        if (has(o, "wide")) {
            if (bits != 32)
                unsupported(c, o->buf);
            E(c, "%s %s, null, %s, %s, %s", TSIGNED(t) ? "v_mad_i64_i32" : "v_mad_u64_u32", R2(d), src(c, A(c, 1), 0), src(c, A(c, 2), 0), src64(c, A(c, 3)));
            return;
        }
        if (has(o, "hi") || has(o, "cc"))
            unsupported(c, o->buf);
        if (bits == 64) {
            int a = opv(c, A(c, 1), 2), b = opv(c, A(c, 2), 2), cc = opv(c, A(c, 3), 2), x = T(c, 1), y = T(c, 1), r = T(c, 2);
            E(c, "v_mad_u64_u32 %s, null, %s, %s, %s", R2(r), R(a, 0, 1), R(b, 0, 1), R2(cc));
            E(c, "v_mul_lo_u32 %s, %s, %s", R1(x), R(a, 0, 1), R(b, 1, 1));
            E(c, "v_mul_lo_u32 %s, %s, %s", R1(y), R(a, 1, 1), R(b, 0, 1));
            E(c, "v_add3_u32 %s, %s, %s, %s", R(d, 1, 1), R(r, 1, 1), R1(x), R1(y));
            E(c, "v_mov_b32 %s, %s", R(d, 0, 1), R(r, 0, 1));
            return;
        }
        {
            int r = T(c, 1);
            const char *a = src(c, A(c, 1), 0), *b = src(c, A(c, 2), 0);
            E(c, "v_mul_lo_u32 %s, %s, %s", R1(r), a, b);
            E(c, "v_add_nc_u32 %s, %s, %s", R1(d), R1(r), src(c, A(c, 3), 0));
        }
        return;
    }
    if (!strcmp(base, "div") || !strcmp(base, "rem")) {
        int rem = base[0] == 'r';
        if (!fl) {
            if (bits == 64)
                div64(c, o, rem);
            else if (bits == 32)
                div32(c, o, rem);
            else
                unsupported(c, o->buf);
            return;
        }
        d = dst(c, A(c, 0));
        if (bits == 32) {
            int a = opv(c, A(c, 1), 1), b = opv(c, A(c, 2), 1);
            if (has(o, "approx") || has(o, "full")) {
                int r = T(c, 1);
                E(c, "v_rcp_f32 %s, %s", R1(r), R1(b));
                E(c, "v_mul_f32 %s, %s, %s", R1(d), R1(a), R1(r));
            } else
                fdiv32(c, R1(a), R1(b), d);
        } else if (bits == 64) {
            int a = opv(c, A(c, 1), 2), b = opv(c, A(c, 2), 2);
            fdiv64(c, R2(a), R2(b), d);
        } else
            unsupported(c, o->buf);
        return;
    }
    if (!strcmp(base, "neg")) {
        d = dst(c, A(c, 0));
        if (fl) {
            if (bits == 64) {
                int a = opv(c, A(c, 1), 2);
                E(c, "v_mov_b32 %s, %s", R(d, 0, 1), R(a, 0, 1));
                E(c, "v_xor_b32 %s, 0x80000000, %s", R(d, 1, 1), R(a, 1, 1));
            } else
                E(c, "v_xor_b32 %s, %s, %s", R1(d), bits == 16 ? "0x8000" : !strcmp(t, "f16x2") ? "0x80008000" : "0x80000000", src(c, A(c, 1), 0));
            return;
        }
        if (bits == 64) {
            int a = opv(c, A(c, 1), 2);
            neg64(c, d, a);
        } else
            E(c, "v_sub_nc_u32 %s, 0, %s", R1(d), src(c, A(c, 1), 0));
        return;
    }
    if (!strcmp(base, "abs")) {
        d = dst(c, A(c, 0));
        if (fl) {
            if (bits == 64) {
                int a = opv(c, A(c, 1), 2);
                E(c, "v_mov_b32 %s, %s", R(d, 0, 1), R(a, 0, 1));
                E(c, "v_and_b32 %s, 0x7fffffff, %s", R(d, 1, 1), R(a, 1, 1));
            } else
                E(c, "v_and_b32 %s, %s, %s", R1(d), bits == 16 ? "0x7fff" : !strcmp(t, "f16x2") ? "0x7fff7fff" : "0x7fffffff", src(c, A(c, 1), 0));
            return;
        }
        if (bits == 64) {
            int a = opv(c, A(c, 1), 2), n = T(c, 2);
            neg64(c, n, a);
            E(c, "v_cmp_gt_i32 vcc_lo, 0, %s", R(a, 1, 1));
            E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R(d, 0, 1), R(a, 0, 1), R(n, 0, 1));
            E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R(d, 1, 1), R(a, 1, 1), R(n, 1, 1));
        } else {
            const char *a = wide(c, A(c, 1), t);
            int n = T(c, 1), x = T(c, 1);
            E(c, "v_mov_b32 %s, %s", R1(x), a);
            E(c, "v_sub_nc_u32 %s, 0, %s", R1(n), R1(x));
            E(c, "v_max_i32 %s, %s, %s", R1(d), R1(x), R1(n));
        }
        return;
    }
    if (!strcmp(base, "min") || !strcmp(base, "max")) {
        int mx = base[1] == 'a';
        d = dst(c, A(c, 0));
        if (fl) {
            if (bits == 64 || bits == 32) {
                /* As PTX has it: one NaN operand, the other (the device's max of a signaling NaN is a NaN); two
                   (or .NaN and one), the canonical NaN */
                int w = bits / 32, a = opv(c, A(c, 1), w), b = opv(c, A(c, 2), w), k;
                const char *ft = bits == 64 ? "f64" : "f32";
                E(c, "v_%s_%s %s, %s, %s", mx ? "max" : "min", ft, R(d, 0, w), R(a, 0, w), R(b, 0, w));
                if (has(o, "NaN")) {
                    E(c, "v_cmp_u_%s vcc_lo, %s, %s", ft, R(a, 0, w), R(b, 0, w));
                } else {
                    E(c, "v_cmp_u_%s vcc_lo, %s, %s", ft, R(a, 0, w), R(a, 0, w));
                    for (k = 0; k < w; k++)
                        E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R(d, k, 1), R(d, k, 1), R(b, k, 1));
                    E(c, "v_cmp_u_%s vcc_lo, %s, %s", ft, R(b, 0, w), R(b, 0, w));
                    for (k = 0; k < w; k++)
                        E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R(d, k, 1), R(d, k, 1), R(a, k, 1));
                    E(c, "v_cmp_u_%s vcc_lo, %s, %s", ft, R(d, 0, w), R(d, 0, w));
                }
                if (w == 2) {
                    E(c, "v_cndmask_b32 %s, %s, 0, vcc_lo", R(d, 0, 1), R(d, 0, 1));
                    E(c, "v_cndmask_b32 %s, %s, 0x7ff80000, vcc_lo", R(d, 1, 1), R(d, 1, 1));
                } else
                    E(c, "v_cndmask_b32 %s, %s, 0x7fffffff, vcc_lo", R1(d), R1(d));
            } else if (!strcmp(t, "f16x2"))
                bin(c, mx ? "v_pk_max_f16" : "v_pk_min_f16", 0);
            else if (!strcmp(t, "f16"))
                bin(c, mx ? "v_max_f16" : "v_min_f16", 0);
            else
                unsupported(c, o->buf);
            return;
        }
        if (bits == 64) {
            int a = opv(c, A(c, 1), 2), b = opv(c, A(c, 2), 2);
            E(c, "v_cmp_%s_%s64 vcc_lo, %s, %s", mx ? "gt" : "lt", TSIGNED(t) ? "i" : "u", R2(a), R2(b));
            E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R(d, 0, 1), R(b, 0, 1), R(a, 0, 1));
            E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R(d, 1, 1), R(b, 1, 1), R(a, 1, 1));
            return;
        }
        if (bits == 32) {
            bin(c, mx ? (TSIGNED(t) ? "v_max_i32" : "v_max_u32") : (TSIGNED(t) ? "v_min_i32" : "v_min_u32"), 0);
            return;
        }
        {
            const char *a = wide(c, A(c, 1), t), *b = wide(c, A(c, 2), t);
            E(c, "%s %s, %s, %s", mx ? (TSIGNED(t) ? "v_max_i32" : "v_max_u32") : (TSIGNED(t) ? "v_min_i32" : "v_min_u32"), R1(d), a, b);
        }
        return;
    }
    unsupported(c, o->buf);
}

/* d (a float of type ft) a NaN: then the bits v, the one NaN the NVIDIA devices give */
static void nanfix(struct pg_ctx *c, int d, const char *ft, unsigned v)
{
    E(c, "v_cmp_u_%s vcc_lo, %s, %s", ft, R1(d), R1(d));
    E(c, "v_cndmask_b32 %s, %s, 0x%x, vcc_lo", R1(d), R1(d), v);
}

static void lower_cvt(struct pg_ctx *c, const struct opn *o)
{
    const char *dt = otype(o, 0), *st = otype(o, 1);
    int db = tbits(dt), sb = tbits(st), df = TFLOAT(dt), sf = TFLOAT(st);
    int d = dst(c, A(c, 0)), qs = A(c, 1);
    const char *rnd = has(o, "rzi") ? "rzi" : has(o, "rni") ? "rni" : has(o, "rmi") ? "rmi" : has(o, "rpi") ? "rpi" : has(o, "rz") ? "rz" : has(o, "rm") ? "rm" : has(o, "rp") ? "rp" : "rn";
    int sat = has(o, "sat");
    if (!df && !sf) { /* integer to integer */
        const char *w = wide(c, qs, st);
        if (db == 64) {
            if (sb == 64) {
                int a = opv(c, qs, 2);
                E(c, "v_mov_b32 %s, %s", R(d, 0, 1), R(a, 0, 1));
                E(c, "v_mov_b32 %s, %s", R(d, 1, 1), R(a, 1, 1));
                return;
            }
            E(c, "v_mov_b32 %s, %s", R(d, 0, 1), w);
            if (TSIGNED(st))
                E(c, "v_ashrrev_i32 %s, 31, %s", R(d, 1, 1), R(d, 0, 1));
            else
                E(c, "v_mov_b32 %s, 0", R(d, 1, 1));
            return;
        }
        if (sat && !(db == 32 && sb == 32 && TSIGNED(dt) == TSIGNED(st)))
            unsupported(c, o->buf);
        if (sb == 64)
            w = R(opv(c, qs, 2), 0, 1);
        if (db == 32)
            E(c, "v_mov_b32 %s, %s", R1(d), w);
        else
            E(c, "%s %s, %s, 0, %d", TSIGNED(dt) ? "v_bfe_i32" : "v_bfe_u32", R1(d), w, db);
        return;
    }
    if (!strcmp(dt, "tf32") && !strcmp(st, "f32")) {
        /* f32 to tf32 (an f32 with 10 bits of fraction): rna to nearest, ties away; rn (rz) ties to even (toward 0);
           NaN and the infinities as they are */
        int a = opv(c, qs, 1), t = T(c, 1), x = T(c, 1);
        if (has(o, "rna"))
            E(c, "v_add_nc_u32 %s, 0x1000, %s", R1(x), R1(a));
        else if (has(o, "rz"))
            E(c, "v_mov_b32 %s, %s", R1(x), R1(a));
        else {
            E(c, "v_bfe_u32 %s, %s, 13, 1", R1(t), R1(a));
            E(c, "v_add3_u32 %s, %s, %s, 0xfff", R1(x), R1(a), R1(t));
        }
        E(c, "v_and_b32 %s, 0xffffe000, %s", R1(x), R1(x));
        E(c, "v_and_b32 %s, 0x7f800000, %s", R1(t), R1(a));
        E(c, "v_cmp_eq_u32 vcc_lo, 0x7f800000, %s", R1(t));
        E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R1(d), R1(x), R1(a));
        return;
    }
    if ((!strcmp(dt, "bf16x2") || !strcmp(dt, "f16x2")) && !strcmp(st, "f32")) {
        /* two floats into a pair: the first operand the upper half */
        int h, r[2], relu = has(o, "relu");
        if (strcmp(rnd, "rn") || cur->nop != 3)
            unsupported(c, o->buf);
        for (h = 0; h < 2; h++) {
            int a = opv(c, A(c, 1 + h), 1), x = T(c, 1);
            r[h] = T(c, 1);
            E(c, "v_mov_b32 %s, %s", R1(x), R1(a));
            if (relu)
                E(c, "v_max_f32 %s, 0, %s", R1(x), R1(x));
            if (dt[0] == 'b') {
                int t = T(c, 1);
                E(c, "v_bfe_u32 %s, %s, 16, 1", R1(t), R1(x));
                E(c, "v_add3_u32 %s, %s, %s, 0x7fff", R1(r[h]), R1(x), R1(t));
                E(c, "v_lshrrev_b32 %s, 16, %s", R1(r[h]), R1(r[h]));
            } else {
                E(c, "v_cvt_f16_f32 %s, %s%s", R1(r[h]), R1(x), sat ? " clamp" : "");
                E(c, "v_and_b32 %s, 0xffff, %s", R1(r[h]), R1(r[h]));
            }
            E(c, "v_cmp_u_f32 vcc_lo, %s, %s", R1(a), R1(a));
            E(c, "v_cndmask_b32 %s, %s, 0x7fff, vcc_lo", R1(r[h]), R1(r[h]));
        }
        E(c, "v_lshl_or_b32 %s, %s, 16, %s", R1(d), R1(r[0]), R1(r[1]));
        return;
    }
    if (df && sf) {
        if (db == sb) { /* rounding to an integer, or ftz / sat */
            const char *ins = !strcmp(rnd, "rni") ? "rndne" : !strcmp(rnd, "rzi") ? "trunc" : !strcmp(rnd, "rmi") ? "floor" : !strcmp(rnd, "rpi") ? "ceil" : 0;
            if (db == 64) {
                if (ins)
                    E(c, "v_%s_f64 %s, %s", ins, R2(d), src64(c, qs));
                else {
                    int a = opv(c, qs, 2);
                    E(c, "v_mov_b32 %s, %s", R(d, 0, 1), R(a, 0, 1));
                    E(c, "v_mov_b32 %s, %s", R(d, 1, 1), R(a, 1, 1));
                }
            } else if (db == 32) {
                if (ins) {
                    E(c, "v_%s_f32 %s, %s%s", ins, R1(d), src(c, qs, 0), sat ? " clamp" : "");
                    nanfix(c, d, "f32", 0x7fffffff);
                } else
                    E(c, "v_mul_f32 %s, 1.0, %s%s", R1(d), src(c, qs, 0), sat ? " clamp" : "");
            } else if (!strcmp(dt, "f16")) {
                if (ins)
                    E(c, "v_%s_f16 %s, %s%s", ins, R1(d), src(c, qs, 0), sat ? " clamp" : "");
                else
                    E(c, "v_mul_f16 %s, 1.0, %s%s", R1(d), src(c, qs, 0), sat ? " clamp" : "");
                nanfix(c, d, "f16", 0x7fff);
            } else
                unsupported(c, o->buf);
            return;
        }
        if (db == 64 && sb == 32) {
            E(c, "v_cvt_f64_f32 %s, %s", R2(d), src(c, qs, 0));
            return;
        }
        if (db == 32 && sb == 64) {
            if (strcmp(rnd, "rn"))
                unsupported(c, o->buf);
            E(c, "v_cvt_f32_f64 %s, %s%s", R1(d), src64(c, qs), sat ? " clamp" : "");
            return;
        }
        if (db == 32 && !strcmp(st, "f16")) {
            E(c, "v_cvt_f32_f16 %s, %s", R1(d), src(c, qs, 0));
            return;
        }
        if (db == 32 && !strcmp(st, "bf16")) {
            E(c, "v_lshlrev_b32 %s, 16, %s", R1(d), src(c, qs, 0));
            return;
        }
        if (!strcmp(dt, "f16") && sb == 32) {
            if (strcmp(rnd, "rn"))
                unsupported(c, o->buf);
            E(c, "v_cvt_f16_f32 %s, %s%s", R1(d), src(c, qs, 0), sat ? " clamp" : "");
            nanfix(c, d, "f16", 0x7fff);
            return;
        }
        if (!strcmp(dt, "f16") && sb == 64) { /* (through f32: rounded twice) */
            int t = T(c, 1);
            E(c, "v_cvt_f32_f64 %s, %s", R1(t), src64(c, qs));
            E(c, "v_cvt_f16_f32 %s, %s", R1(d), R1(t));
            nanfix(c, d, "f16", 0x7fff);
            return;
        }
        if (!strcmp(dt, "bf16") && sb == 32) {
            /* round to nearest even; a NaN is 0x7fff */
            int a = opv(c, qs, 1), t = T(c, 1), r = T(c, 1);
            E(c, "v_bfe_u32 %s, %s, 16, 1", R1(t), R1(a));
            E(c, "v_add3_u32 %s, %s, %s, 0x7fff", R1(r), R1(a), R1(t));
            E(c, "v_lshrrev_b32 %s, 16, %s", R1(r), R1(r));
            E(c, "v_cmp_u_f32 vcc_lo, %s, %s", R1(a), R1(a));
            E(c, "v_cndmask_b32 %s, %s, 0x7fff, vcc_lo", R1(d), R1(r));
            return;
        }
        unsupported(c, o->buf);
    }
    if (df) { /* integer to float */
        if (db == 32 || db == 64) {
            if (sb <= 32) {
                const char *w = wide(c, qs, st);
                if (db == 32)
                    E(c, "%s %s, %s", TSIGNED(st) ? "v_cvt_f32_i32" : "v_cvt_f32_u32", R1(d), w);
                else
                    E(c, "%s %s, %s", TSIGNED(st) ? "v_cvt_f64_i32" : "v_cvt_f64_u32", R2(d), w);
                return;
            }
            {
                int a = opv(c, qs, 2), hi = T(c, 2), lo = T(c, 2), r = db == 64 ? d : T(c, 2);
                E(c, "%s %s, %s", TSIGNED(st) ? "v_cvt_f64_i32" : "v_cvt_f64_u32", R2(hi), R(a, 1, 1));
                E(c, "v_ldexp_f64 %s, %s, 32", R2(hi), R2(hi));
                E(c, "v_cvt_f64_u32 %s, %s", R2(lo), R(a, 0, 1));
                E(c, "v_add_f64 %s, %s, %s", R2(r), R2(hi), R2(lo));
                if (db == 32)
                    E(c, "v_cvt_f32_f64 %s, %s", R1(d), R2(r));
                return;
            }
        }
        if (!strcmp(dt, "f16") && sb <= 32) {
            int t = T(c, 1);
            const char *w = wide(c, qs, st);
            E(c, "%s %s, %s", TSIGNED(st) ? "v_cvt_f32_i32" : "v_cvt_f32_u32", R1(t), w);
            E(c, "v_cvt_f16_f32 %s, %s", R1(d), R1(t));
            return;
        }
        unsupported(c, o->buf);
    }
    /* float to integer */
    {
        const char *ins = !strcmp(rnd, "rni") ? "rndne" : !strcmp(rnd, "rmi") ? "floor" : !strcmp(rnd, "rpi") ? "ceil" : "trunc";
        if (!strcmp(st, "f16") || !strcmp(st, "bf16")) {
            int t = T(c, 1);
            if (st[0] == 'b')
                E(c, "v_lshlrev_b32 %s, 16, %s", R1(t), src(c, qs, 0));
            else
                E(c, "v_cvt_f32_f16 %s, %s", R1(t), src(c, qs, 0));
            E(c, "v_%s_f32 %s, %s", ins, R1(t), R1(t));
            if (db == 64)
                unsupported(c, o->buf);
            E(c, "%s %s, %s", TSIGNED(dt) ? "v_cvt_i32_f32" : "v_cvt_u32_f32", R1(d), R1(t));
            if (db < 32)
                E(c, "%s %s, %s, %s", TSIGNED(dt) ? "v_med3_i32" : "v_min_u32", R1(d), R1(d), TSIGNED(dt) ? (db == 16 ? "0xffff8000, 0x7fff" : "0xffffff80, 0x7f") : (db == 16 ? "0xffff" : "0xff"));
            return;
        }
        if (db <= 32) {
            if (sb == 32) {
                int t = T(c, 1);
                E(c, "v_%s_f32 %s, %s", ins, R1(t), src(c, qs, 0));
                E(c, "%s %s, %s", TSIGNED(dt) ? "v_cvt_i32_f32" : "v_cvt_u32_f32", R1(d), R1(t));
            } else {
                int t = T(c, 2);
                E(c, "v_%s_f64 %s, %s", ins, R2(t), src64(c, qs));
                E(c, "%s %s, %s", TSIGNED(dt) ? "v_cvt_i32_f64" : "v_cvt_u32_f64", R1(d), R2(t));
            }
            if (db < 32) {
                if (TSIGNED(dt))
                    E(c, "v_med3_i32 %s, %s, %d, %d", R1(d), R1(d), db == 16 ? -32768 : -128, db == 16 ? 32767 : 127);
                else
                    E(c, "v_min_u32 %s, %s, %d", R1(d), R1(d), db == 16 ? 65535 : 255);
            }
            if (sb == 64) { /* a NaN double: the top bit of the type (as sm_120 has it), not 0 */
                unsigned top = TSIGNED(dt) ? (unsigned)(-(1LL << (db - 1))) : 1u << (db - 1);
                int a = opv(c, qs, 2);
                E(c, "v_cmp_u_f64 vcc_lo, %s, %s", R2(a), R2(a));
                E(c, "v_cndmask_b32 %s, %s, 0x%x, vcc_lo", R1(d), R1(d), top);
            }
            return;
        }
        /* to 64 bits: through f64 (t = trunc(x); hi = floor(t / 2^32); lo = t - hi * 2^32) */
        {
            int x = T(c, 2), hi = T(c, 2), lo = T(c, 2), k = T(c, 2), neg = T(c, 1);
            if (sb == 32) {
                int t = T(c, 1);
                E(c, "v_%s_f32 %s, %s", ins, R1(t), src(c, qs, 0));
                E(c, "v_cvt_f64_f32 %s, %s", R2(x), R1(t));
            } else
                E(c, "v_%s_f64 %s, %s", ins, R2(x), src64(c, qs));
            int ax = x;
            if (TSIGNED(dt)) { /* |x|, and negated at the end */
                ax = T(c, 2);
                E(c, "v_cmp_gt_f64 vcc_lo, 0, %s", R2(x));
                E(c, "v_cndmask_b32 %s, 0, 1, vcc_lo", R1(neg));
                E(c, "v_mov_b32 %s, %s", R(ax, 0, 1), R(x, 0, 1));
                E(c, "v_and_b32 %s, 0x7fffffff, %s", R(ax, 1, 1), R(x, 1, 1));
            }
            E(c, "v_mov_b32 %s, 0", R(k, 0, 1));
            E(c, "v_mov_b32 %s, 0x3df00000", R(k, 1, 1)); /* 2^-32 */
            E(c, "v_mul_f64 %s, %s, %s", R2(hi), R2(ax), R2(k));
            E(c, "v_floor_f64 %s, %s", R2(hi), R2(hi));
            E(c, "v_mov_b32 %s, 0xc1f00000", R(k, 1, 1)); /* -2^32 */
            E(c, "v_fma_f64 %s, %s, %s, %s", R2(lo), R2(hi), R2(k), R2(ax));
            E(c, "v_cvt_u32_f64 %s, %s", R(d, 0, 1), R2(lo));
            E(c, "v_cvt_u32_f64 %s, %s", R(d, 1, 1), R2(hi));
            if (TSIGNED(dt)) {
                int n = T(c, 2);
                neg64(c, n, d);
                E(c, "v_cmp_ne_u32 vcc_lo, 0, %s", R1(neg));
                E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R(d, 0, 1), R(d, 0, 1), R(n, 0, 1));
                E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R(d, 1, 1), R(d, 1, 1), R(n, 1, 1));
                /* saturated: x >= 2^63 the largest, x < -2^63 or a NaN the smallest */
                E(c, "v_mov_b32 %s, 0x43e00000", R(k, 1, 1));
                E(c, "v_cmp_le_f64 vcc_lo, %s, %s", R2(k), R2(x));
                E(c, "v_cndmask_b32 %s, %s, -1, vcc_lo", R(d, 0, 1), R(d, 0, 1));
                E(c, "v_cndmask_b32 %s, %s, 0x7fffffff, vcc_lo", R(d, 1, 1), R(d, 1, 1));
                E(c, "v_mov_b32 %s, 0xc3e00000", R(k, 1, 1));
                E(c, "v_cmp_nge_f64 vcc_lo, %s, %s", R2(x), R2(k));
                E(c, "v_cndmask_b32 %s, %s, 0, vcc_lo", R(d, 0, 1), R(d, 0, 1));
                E(c, "v_cndmask_b32 %s, %s, 0x80000000, vcc_lo", R(d, 1, 1), R(d, 1, 1));
            } else {
                /* x >= 2^64 all ones, x < 0 zero, a NaN 2^63 */
                E(c, "v_mov_b32 %s, 0x43f00000", R(k, 1, 1));
                E(c, "v_cmp_le_f64 vcc_lo, %s, %s", R2(k), R2(x));
                E(c, "v_cndmask_b32 %s, %s, -1, vcc_lo", R(d, 0, 1), R(d, 0, 1));
                E(c, "v_cndmask_b32 %s, %s, -1, vcc_lo", R(d, 1, 1), R(d, 1, 1));
                E(c, "v_cmp_gt_f64 vcc_lo, 0, %s", R2(x));
                E(c, "v_cndmask_b32 %s, %s, 0, vcc_lo", R(d, 0, 1), R(d, 0, 1));
                E(c, "v_cndmask_b32 %s, %s, 0, vcc_lo", R(d, 1, 1), R(d, 1, 1));
                E(c, "v_cmp_u_f64 vcc_lo, %s, %s", R2(x), R2(x));
                E(c, "v_cndmask_b32 %s, %s, 0, vcc_lo", R(d, 0, 1), R(d, 0, 1));
                E(c, "v_cndmask_b32 %s, %s, 0x80000000, vcc_lo", R(d, 1, 1), R(d, 1, 1));
            }
        }
    }
}

static void lower_setp(struct pg_ctx *c, const struct opn *o)
{
    const char *t = otype(o, 0), *cmp = o->m[0], *bop = 0;
    int qd = A(c, 0), p, q, r = T(c, 1);
    if (o->nm > 2 && (!strcmp(o->m[1], "and") || !strcmp(o->m[1], "or") || !strcmp(o->m[1], "xor")))
        bop = o->m[1];
    if (has(o, "ftz") && o->nm > 1 && !strcmp(o->m[1], "ftz") && o->nm > 3 && (!strcmp(o->m[2], "and") || !strcmp(o->m[2], "or") || !strcmp(o->m[2], "xor")))
        bop = o->m[2];
    p = dst(c, qd);
    q = c->q[qd].reg2;
    compare(c, cmp, t, A(c, 1), A(c, 2));
    E(c, "v_cndmask_b32 %s, 0, 1, vcc_lo", R1(r));
    if (bop) {
        const char *ins = !strcmp(bop, "and") ? "v_and_b32" : !strcmp(bop, "or") ? "v_or_b32" : "v_xor_b32";
        int cq = A(c, 3), cv = opv(c, cq, 1);
        E(c, "%s %s, %s, %s", ins, R1(p), R1(r), R1(cv));
        if (q >= 0) {
            int nr = T(c, 1);
            E(c, "v_xor_b32 %s, 1, %s", R1(nr), R1(r));
            E(c, "%s %s, %s, %s", ins, R1(q), R1(nr), R1(cv));
        }
        return;
    }
    E(c, "v_mov_b32 %s, %s", R1(p), R1(r));
    if (q >= 0)
        E(c, "v_xor_b32 %s, 1, %s", R1(q), R1(r));
}

static void lower_selp(struct pg_ctx *c, const struct opn *o)
{
    const char *t = otype(o, 0);
    int d = dst(c, A(c, 0)), nd = tbits(t) == 64 ? 2 : 1, k;
    int a = opv(c, A(c, 1), nd), b = opv(c, A(c, 2), nd);
    predvcc(c, A(c, 3));
    for (k = 0; k < nd; k++)
        E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R(d, k, 1), R(b, k, 1), R(a, k, 1));
}

/* bit operations */
static void lower_bits(struct pg_ctx *c, const struct opn *o)
{
    const char *b = o->base, *t = otype(o, 0);
    int bits = tbits(t), d = dst(c, A(c, 0));
    if (!strcmp(b, "not")) {
        if (!strcmp(t, "pred"))
            E(c, "v_xor_b32 %s, 1, %s", R1(d), src(c, A(c, 1), 0));
        else if (bits == 64) {
            int a = opv(c, A(c, 1), 2);
            E(c, "v_not_b32 %s, %s", R(d, 0, 1), R(a, 0, 1));
            E(c, "v_not_b32 %s, %s", R(d, 1, 1), R(a, 1, 1));
        } else
            E(c, "v_not_b32 %s, %s", R1(d), src(c, A(c, 1), 0));
        return;
    }
    if (!strcmp(b, "popc")) {
        if (bits == 64) {
            int a = opv(c, A(c, 1), 2), x = T(c, 1);
            E(c, "v_bcnt_u32_b32 %s, %s, 0", R1(x), R(a, 0, 1));
            E(c, "v_bcnt_u32_b32 %s, %s, %s", R1(d), R(a, 1, 1), R1(x));
        } else
            E(c, "v_bcnt_u32_b32 %s, %s, 0", R1(d), src(c, A(c, 1), 0));
        return;
    }
    if (!strcmp(b, "clz")) {
        if (bits == 64) {
            int a = opv(c, A(c, 1), 2), h = T(c, 1), l = T(c, 1);
            E(c, "v_ffbh_u32 %s, %s", R1(h), R(a, 1, 1));
            E(c, "v_ffbh_u32 %s, %s", R1(l), R(a, 0, 1));
            E(c, "v_min_u32 %s, 32, %s", R1(l), R1(l));
            E(c, "v_add_nc_u32 %s, 32, %s", R1(l), R1(l));
            E(c, "v_min_u32 %s, %s, %s", R1(d), R1(h), R1(l));
        } else {
            int x = T(c, 1);
            E(c, "v_ffbh_u32 %s, %s", R1(x), src(c, A(c, 1), 0));
            E(c, "v_min_u32 %s, 32, %s", R1(d), R1(x));
        }
        return;
    }
    if (!strcmp(b, "brev")) {
        if (bits == 64) {
            int a = opv(c, A(c, 1), 2);
            E(c, "v_bfrev_b32 %s, %s", R(d, 0, 1), R(a, 1, 1));
            E(c, "v_bfrev_b32 %s, %s", R(d, 1, 1), R(a, 0, 1));
        } else
            E(c, "v_bfrev_b32 %s, %s", R1(d), src(c, A(c, 1), 0));
        return;
    }
    if (!strcmp(b, "bfind")) {
        /* the position of the most significant 1 (or, signed, the first bit unlike the sign); -1 if none */
        int x = T(c, 1);
        if (bits == 64) {
            int a = opv(c, A(c, 1), 2), h = T(c, 1), l = T(c, 1);
            if (TSIGNED(t))
                unsupported(c, o->buf);
            E(c, "v_ffbh_u32 %s, %s", R1(h), R(a, 1, 1));
            E(c, "v_ffbh_u32 %s, %s", R1(l), R(a, 0, 1));
            E(c, "v_add_nc_u32 %s, 32, %s", R1(x), R1(l));
            E(c, "v_cmp_eq_u32 vcc_lo, -1, %s", R1(l));
            E(c, "v_cndmask_b32 %s, %s, -1, vcc_lo", R1(x), R1(x));
            E(c, "v_cmp_ne_u32 vcc_lo, 0, %s", R(a, 1, 1));
            E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R1(x), R1(x), R1(h)); /* the shift amount, -1 if none */
            if (has(o, "shiftamt"))
                E(c, "v_mov_b32 %s, %s", R1(d), R1(x));
            else {
                E(c, "v_sub_nc_u32 %s, 63, %s", R1(d), R1(x));
                E(c, "v_cmp_eq_u32 vcc_lo, -1, %s", R1(x));
                E(c, "v_cndmask_b32 %s, %s, -1, vcc_lo", R1(d), R1(d));
            }
            return;
        }
        if (TSIGNED(t))
            E(c, "v_ffbh_i32 %s, %s", R1(x), src(c, A(c, 1), 0));
        else
            E(c, "v_ffbh_u32 %s, %s", R1(x), src(c, A(c, 1), 0));
        if (has(o, "shiftamt"))
            E(c, "v_mov_b32 %s, %s", R1(d), R1(x));
        else {
            E(c, "v_sub_nc_u32 %s, 31, %s", R1(d), R1(x));
            E(c, "v_cmp_eq_u32 vcc_lo, -1, %s", R1(x));
            E(c, "v_cndmask_b32 %s, %s, -1, vcc_lo", R1(d), R1(d));
        }
        return;
    }
    if (!strcmp(b, "bfe")) {
        if (bits == 64)
            unsupported(c, o->buf);
        {
            const char *a = src(c, A(c, 1), 0), *p = src(c, A(c, 2), 0), *l = src(c, A(c, 3), 0);
            E(c, "%s %s, %s, %s, %s", TSIGNED(t) ? "v_bfe_i32" : "v_bfe_u32", R1(d), a, p, l);
        }
        return;
    }
    if (!strcmp(b, "bfi")) {
        int m = T(c, 1), s = T(c, 1);
        if (bits == 64)
            unsupported(c, o->buf);
        E(c, "v_bfm_b32 %s, %s, %s", R1(m), src(c, A(c, 4), 0), src(c, A(c, 3), 0));
        E(c, "v_lshlrev_b32 %s, %s, %s", R1(s), src(c, A(c, 3), 0), src(c, A(c, 1), 0));
        E(c, "v_bfi_b32 %s, %s, %s, %s", R1(d), R1(m), R1(s), src(c, A(c, 2), 0));
        return;
    }
    if (!strcmp(b, "prmt")) {
        struct qop *sel = &c->q[A(c, 3)];
        unsigned ps, vs = 0;
        int i;
        if (o->nm > 1 || sel->kind != Q_IMM) {
            /* any selector: byte by byte */
            int a = opv(c, A(c, 1), 1), bb = opv(c, A(c, 2), 1), sv = opv(c, A(c, 3), 1), acc = T(c, 1), x = T(c, 2), ab = T(c, 2), sh = T(c, 1), y = T(c, 1), sg = T(c, 1);
            if (o->nm > 1)
                unsupported(c, o->buf);
            E(c, "v_mov_b32 %s, %s", R(ab, 0, 1), R1(a));
            E(c, "v_mov_b32 %s, %s", R(ab, 1, 1), R1(bb));
            E(c, "v_mov_b32 %s, 0", R1(acc));
            for (i = 0; i < 4; i++) {
                E(c, "v_bfe_u32 %s, %s, %d, 3", R1(sh), R1(sv), 4 * i);
                E(c, "v_lshlrev_b32 %s, 3, %s", R1(sh), R1(sh));
                E(c, "v_lshrrev_b64 %s, %s, %s", R2(x), R1(sh), R2(ab));
                E(c, "v_and_b32 %s, 0xff, %s", R1(y), R(x, 0, 1));
                E(c, "v_bfe_i32 %s, %s, 7, 1", R1(sg), R1(y));
                E(c, "v_and_b32 %s, 0xff, %s", R1(sg), R1(sg));
                E(c, "v_bfe_u32 %s, %s, %d, 1", R1(sh), R1(sv), 4 * i + 3);
                E(c, "v_cmp_ne_u32 vcc_lo, 0, %s", R1(sh));
                E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R1(y), R1(y), R1(sg));
                E(c, "v_lshl_or_b32 %s, %s, %d, %s", R1(acc), R1(y), 8 * i, R1(acc));
            }
            E(c, "v_mov_b32 %s, %s", R1(d), R1(acc));
            return;
        }
        ps = (unsigned)sel->v;
        for (i = 0; i < 4; i++) {
            unsigned n = ps >> (4 * i) & 15, s;
            if (n & 8) {
                if (!(n & 1))
                    unsupported(c, "prmt replicating the sign of an even byte");
                s = 8 + ((n & 7) >> 1);
            } else
                s = n & 7;
            vs |= s << (8 * i);
        }
        E(c, "v_perm_b32 %s, %s, %s, 0x%x", R1(d), src(c, A(c, 2), 0), src(c, A(c, 1), 0), vs);
        return;
    }
    if (!strcmp(b, "shf")) {
        int l = has(o, "l"), clamp = has(o, "clamp");
        int a = opv(c, A(c, 1), 1), hb = opv(c, A(c, 2), 1), n = T(c, 1);
        struct qop *nq = &c->q[A(c, 3)];
        if (nq->kind == Q_IMM) {
            long long k = nq->v;
            k = clamp ? (k > 32 ? 32 : k) : (k & 31);
            if (k == 0)
                E(c, "v_mov_b32 %s, %s", R1(d), R1(l ? hb : a));
            else if (k == 32)
                E(c, "v_mov_b32 %s, %s", R1(d), R1(l ? a : hb));
            else
                E(c, "v_alignbit_b32 %s, %s, %s, %d", R1(d), R1(hb), R1(a), (int)(l ? 32 - k : k));
            return;
        }
        E(c, "v_mov_b32 %s, %s", R1(n), src(c, A(c, 3), 0));
        if (clamp)
            E(c, "v_min_u32 %s, 32, %s", R1(n), R1(n));
        else
            E(c, "v_and_b32 %s, 31, %s", R1(n), R1(n));
        {
            int k = T(c, 1), r = T(c, 1);
            if (l)
                E(c, "v_sub_nc_u32 %s, 32, %s", R1(k), R1(n));
            else
                E(c, "v_mov_b32 %s, %s", R1(k), R1(n));
            E(c, "v_alignbit_b32 %s, %s, %s, %s", R1(r), R1(hb), R1(a), R1(k));
            /* k == 32 (or 0 for the left): the other word */
            E(c, "v_cmp_eq_u32 vcc_lo, 0, %s", R1(n));
            E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R1(r), R1(r), R1(l ? hb : a));
            E(c, "v_cmp_eq_u32 vcc_lo, 32, %s", R1(n));
            E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R1(d), R1(r), R1(l ? a : hb));
        }
        return;
    }
    if (!strcmp(b, "copysign")) {
        if (tbits(t) == 64) {
            int a = opv(c, A(c, 1), 2), s = opv(c, A(c, 2), 2);
            E(c, "v_mov_b32 %s, %s", R(d, 0, 1), R(s, 0, 1));
            E(c, "v_bfi_b32 %s, 0x7fffffff, %s, %s", R(d, 1, 1), R(s, 1, 1), R(a, 1, 1));
        } else {
            int a = opv(c, A(c, 1), 1), s = opv(c, A(c, 2), 1);
            E(c, "v_bfi_b32 %s, 0x7fffffff, %s, %s", R1(d), R1(s), R1(a));
        }
        return;
    }
    unsupported(c, o->buf);
}

static void lower_math(struct pg_ctx *c, const struct opn *o)
{
    const char *b = o->base, *t = otype(o, 0);
    int bits = tbits(t), d = dst(c, A(c, 0));
    if (!strcmp(b, "sqrt")) {
        if (bits == 64)
            fsqrt64(c, src64(c, A(c, 1)), d);
        else if (has(o, "approx"))
            E(c, "v_sqrt_f32 %s, %s", R1(d), src(c, A(c, 1), 0));
        else
            fsqrt32(c, R1(opv(c, A(c, 1), 1)), d);
        return;
    }
    if (!strcmp(b, "rsqrt")) {
        if (bits == 64)
            E(c, "v_rsq_f64 %s, %s", R2(d), src64(c, A(c, 1)));
        else
            E(c, "v_rsq_f32 %s, %s", R1(d), src(c, A(c, 1), 0));
        return;
    }
    if (!strcmp(b, "rcp")) {
        if (bits == 64) {
            if (has(o, "approx"))
                E(c, "v_rcp_f64 %s, %s", R2(d), src64(c, A(c, 1)));
            else {
                int one = T(c, 2);
                E(c, "v_mov_b32 %s, 0", R(one, 0, 1));
                E(c, "v_mov_b32 %s, 0x3ff00000", R(one, 1, 1));
                fdiv64(c, R2(one), R2(opv(c, A(c, 1), 2)), d);
            }
        } else if (has(o, "approx"))
            E(c, "v_rcp_f32 %s, %s", R1(d), src(c, A(c, 1), 0));
        else
            fdiv32(c, "1.0", R1(opv(c, A(c, 1), 1)), d);
        return;
    }
    if (!strcmp(b, "ex2")) {
        if (!strcmp(t, "f16"))
            E(c, "v_exp_f16 %s, %s", R1(d), src(c, A(c, 1), 0));
        else
            E(c, "v_exp_f32 %s, %s", R1(d), src(c, A(c, 1), 0));
        return;
    }
    if (!strcmp(b, "lg2")) {
        E(c, "v_log_f32 %s, %s", R1(d), src(c, A(c, 1), 0));
        return;
    }
    if (!strcmp(b, "sin") || !strcmp(b, "cos")) {
        int x = T(c, 1);
        E(c, "v_mul_f32 %s, 0x3e22f983, %s", R1(x), src(c, A(c, 1), 0)); /* 1 / (2 pi) */
        E(c, "v_%s_f32 %s, %s", b, R1(d), R1(x));
        return;
    }
    if (!strcmp(b, "tanh")) {
        /* 1 - 2 / (exp(2x) + 1), with the sign of x for large |x| handled by the saturation of exp */
        int e = T(c, 1), r = T(c, 1);
        if (bits != 32)
            unsupported(c, o->buf);
        E(c, "v_mul_f32 %s, 0x4038aa3b, %s", R1(e), src(c, A(c, 1), 0)); /* 2 log2(e) */
        E(c, "v_exp_f32 %s, %s", R1(e), R1(e));
        E(c, "v_add_f32 %s, 1.0, %s", R1(e), R1(e));
        E(c, "v_rcp_f32 %s, %s", R1(r), R1(e));
        E(c, "v_fma_f32 %s, -2.0, %s, 1.0", R1(d), R1(r));
        return;
    }
    if (!strcmp(b, "testp")) {
        const char *k = o->m[0];
        int mask = !strcmp(k, "finite") ? 0x1f8 : !strcmp(k, "infinite") ? 0x204 : !strcmp(k, "number") ? 0x3fc : !strcmp(k, "notanumber") ? 3 : !strcmp(k, "normal") ? 0x108 : !strcmp(k, "subnormal") ? 0x90 : 0;
        if (bits == 64)
            E(c, "v_cmp_class_f64 vcc_lo, %s, 0x%x", src64(c, A(c, 1)), mask);
        else
            E(c, "v_cmp_class_f32 vcc_lo, %s, 0x%x", src(c, A(c, 1), 0), mask);
        E(c, "v_cndmask_b32 %s, 0, 1, vcc_lo", R1(d));
        return;
    }
    unsupported(c, o->buf);
}

/* ---- atomics ---- */
static void lower_atom(struct pg_ctx *c, const struct opn *o, int red)
{
    int sp = space(o), k = red ? 0 : 1, qm = A(c, k), qb = A(c, k + 1);
    const char *t = otype(o, 0), *op = 0;
    int bits = tbits(t), nd = bits == 64 ? 2 : 1, d = red ? -1 : dst(c, A(c, 0)), i;
    static const char *ops[] = {"add", "min", "max", "and", "or", "xor", "exch", "cas", "inc", "dec", 0};
    long long off;
    for (i = 0; ops[i]; i++)
        if (has(o, ops[i]))
            op = ops[i];
    if (!op)
        unsupported(c, o->buf);
    if (sp == SP_GEN && c->q[qm].reg < 0 && (c->q[qm].sk == SY_SHARED || c->q[qm].sk == SY_DYNSHARED))
        sp = SP_SHARED;
    if (sp == SP_GEN && c->q[qm].reg < 0 && c->q[qm].sk == SY_GLOBAL)
        sp = SP_GLOBAL;
    if (has(o, "release") || has(o, "acq_rel"))
        waitall(c);
    if (sp == SP_SHARED) {
        int a = maddr(c, qm, sp, &off, 0, 65535), b = opv(c, qb, nd), r = d >= 0 ? d : T(c, nd);
        const char *nm = 0;
        char buf[40];
        if (TFLOAT(t) && !strcmp(op, "add") && bits == 32)
            nm = "ds_add_rtn_f32";
        else if (TFLOAT(t) && (!strcmp(op, "min") || !strcmp(op, "max")) && bits == 32)
            nm = op[1] == 'i' ? "ds_min_rtn_f32" : "ds_max_rtn_f32";
        else if (!TFLOAT(t)) {
            const char *s = !strcmp(op, "add") ? "add_rtn_u" : !strcmp(op, "min") ? (TSIGNED(t) ? "min_rtn_i" : "min_rtn_u") : !strcmp(op, "max") ? (TSIGNED(t) ? "max_rtn_i" : "max_rtn_u")
                          : !strcmp(op, "and") ? "and_rtn_b" : !strcmp(op, "or") ? "or_rtn_b" : !strcmp(op, "xor") ? "xor_rtn_b" : !strcmp(op, "exch") ? "wrxchg_rtn_b" : !strcmp(op, "cas") ? "cmpst_rtn_b"
                          : !strcmp(op, "inc") ? "inc_rtn_u" : "dec_rtn_u";
            sprintf(buf, "ds_%s%d", s, bits);
            nm = buf;
        }
        if (nm && !strcmp(op, "cas")) {
            int nv = opv(c, A(c, k + 2), nd);
            E(c, "%s %s, %s, %s, %s offset:%d", nm, R(r, 0, nd), R1(a), R(b, 0, nd), R(nv, 0, nd), (int)off);
        } else if (nm)
            E(c, "%s %s, %s, %s offset:%d", nm, R(r, 0, nd), R1(a), R(b, 0, nd), (int)off);
        else { /* a loop of compare-and-swap */
            int old = T(c, nd), nw = T(c, nd), lab = newlab(c), out = newlab(c);
            E(c, "%s %s, %s offset:%d", bits == 64 ? "ds_read_b64" : "ds_read_b32", R(old, 0, nd), R1(a), (int)off);
            E(c, "s_waitcnt lgkmcnt(0)");
            E(c, "s_mov_b32 s39, exec_lo");
            loop0(c, lab);
            E(c, "s_cbranch_execz L%d", out);
            if (strcmp(op, "add"))
                unsupported(c, o->buf);
            if (bits == 64)
                E(c, "v_add_f64 %s, %s, %s", R2(nw), R2(old), R2(b));
            else
                E(c, "v_add_f32 %s, %s, %s", R1(nw), R1(old), R1(b));
            E(c, "%s %s, %s, %s, %s offset:%d", bits == 64 ? "ds_cmpst_rtn_b64" : "ds_cmpst_rtn_b32", R(r, 0, nd), R1(a), R(old, 0, nd), R(nw, 0, nd), (int)off);
            E(c, "s_waitcnt lgkmcnt(0)");
            E(c, "%s vcc_lo, %s, %s", bits == 64 ? "v_cmp_ne_u64" : "v_cmp_ne_u32", R(r, 0, nd), R(old, 0, nd));
            for (i = 0; i < nd; i++)
                E(c, "v_mov_b32 %s, %s", R(old, i, 1), R(r, i, 1));
            E(c, "s_and_b32 exec_lo, exec_lo, vcc_lo");
            loop1(c, "s_branch L%d", lab);
            LAB(c, out);
            E(c, "s_mov_b32 exec_lo, s39");
            for (i = 0; i < nd; i++)
                E(c, "v_mov_b32 %s, %s", R(r, i, 1), R(old, i, 1));
            return;
        }
        E(c, "s_waitcnt lgkmcnt(0)");
        return;
    }
    /* global (generic: flat) */
    {
        int fl = sp == SP_GEN;
        int a = maddr(c, qm, fl ? SP_GEN : SP_GLOBAL, &off, fl ? 0 : -2048, fl ? 0 : 2047), b = opv(c, qb, nd), r = d >= 0 ? d : T(c, nd);
        const char *pre = fl ? "flat" : "global";
        char nm[64];
        const char *s = 0;
        if (!TFLOAT(t))
            s = !strcmp(op, "add") ? "add" : !strcmp(op, "min") ? (TSIGNED(t) ? "smin" : "umin") : !strcmp(op, "max") ? (TSIGNED(t) ? "smax" : "umax") : !strcmp(op, "and") ? "and" : !strcmp(op, "or") ? "or"
              : !strcmp(op, "xor") ? "xor" : !strcmp(op, "exch") ? "swap" : !strcmp(op, "cas") ? "cmpswap" : !strcmp(op, "inc") ? "inc" : "dec";
        else if (!strcmp(op, "exch"))
            s = "swap";
        else if (!strcmp(op, "cas"))
            s = "cmpswap";
        if (s && bits == 64 && (!strcmp(s, "inc") || !strcmp(s, "dec")))
            s = 0;
        if (s) {
            sprintf(nm, "%s_atomic_%s%s", pre, s, bits == 64 ? "_x2" : "");
            if (!strcmp(op, "cas")) {
                int nv = opv(c, A(c, k + 2), nd), data = T(c, 2 * nd);
                /* data: the new value, then the one compared with */
                for (i = 0; i < nd; i++) {
                    E(c, "v_mov_b32 %s, %s", R(data, i, 1), R(nv, i, 1));
                    E(c, "v_mov_b32 %s, %s", R(data, nd + i, 1), R(b, i, 1));
                }
                E(c, "%s %s, %s, %s%s glc", nm, R(r, 0, nd), R2(a), R(data, 0, 2 * nd), fl ? "" : ", off");
            } else
                E(c, "%s %s, %s, %s%s glc", nm, R(r, 0, nd), R2(a), R(b, 0, nd), fl ? "" : ", off");
            if (off)
                c->mi[c->nmi - 1].imm = (int)off;
            E(c, "s_waitcnt vmcnt(0) lgkmcnt(0)");
        } else { /* float add / min / max, 64-bit inc / dec: a loop of compare-and-swap */
            int old = T(c, nd), nw = T(c, nd), data = T(c, 2 * nd), lab = newlab(c), out = newlab(c);
            if (off) {
                int t2 = T(c, 2);
                E(c, "v_add_co_u32 %s, vcc_lo, %d, %s", R(t2, 0, 1), (int)off, R(a, 0, 1));
                E(c, "v_add_co_ci_u32 %s, vcc_lo, %d, %s, vcc_lo", R(t2, 1, 1), (int)(off >> 32), R(a, 1, 1));
                a = t2;
            }
            E(c, "%s_load_%s %s, %s%s glc dlc", pre, nd == 2 ? "dwordx2" : "dword", R(old, 0, nd), R2(a), fl ? "" : ", off");
            E(c, "s_waitcnt vmcnt(0) lgkmcnt(0)");
            E(c, "s_mov_b32 s39, exec_lo");
            loop0(c, lab);
            E(c, "s_cbranch_execz L%d", out);
            if (!strcmp(op, "add"))
                E(c, nd == 2 ? "v_add_f64 %s, %s, %s" : "v_add_f32 %s, %s, %s", R(nw, 0, nd), R(old, 0, nd), R(b, 0, nd));
            else if (!strcmp(op, "min") || !strcmp(op, "max"))
                E(c, nd == 2 ? "v_%s_f64 %s, %s, %s" : "v_%s_f32 %s, %s, %s", op, R(nw, 0, nd), R(old, 0, nd), R(b, 0, nd));
            else
                unsupported(c, o->buf);
            for (i = 0; i < nd; i++) {
                E(c, "v_mov_b32 %s, %s", R(data, i, 1), R(nw, i, 1));
                E(c, "v_mov_b32 %s, %s", R(data, nd + i, 1), R(old, i, 1));
            }
            E(c, "%s_atomic_cmpswap%s %s, %s, %s%s glc", pre, nd == 2 ? "_x2" : "", R(r, 0, nd), R2(a), R(data, 0, 2 * nd), fl ? "" : ", off");
            E(c, "s_waitcnt vmcnt(0) lgkmcnt(0)");
            E(c, "%s vcc_lo, %s, %s", nd == 2 ? "v_cmp_ne_u64" : "v_cmp_ne_u32", R(r, 0, nd), R(old, 0, nd));
            for (i = 0; i < nd; i++)
                E(c, "v_mov_b32 %s, %s", R(old, i, 1), R(r, i, 1));
            E(c, "s_and_b32 exec_lo, exec_lo, vcc_lo");
            loop1(c, "s_branch L%d", lab);
            LAB(c, out);
            E(c, "s_mov_b32 exec_lo, s39");
            for (i = 0; i < nd; i++)
                E(c, "v_mov_b32 %s, %s", R(r, i, 1), R(old, i, 1));
        }
    }
    if (has(o, "acquire") || has(o, "acq_rel")) {
        E(c, "buffer_gl0_inv");
        E(c, "buffer_gl1_inv");
    }
}

/* ---- warp-level ---- */
static void lower_shfl(struct pg_ctx *c, const struct opn *o)
{
    int qd = A(c, 0), d = dst(c, qd), p = c->q[qd].reg2;
    int a = opv(c, A(c, 1), 1), lane = T(c, 1), j = T(c, 1), mx = T(c, 1), mn = T(c, 1), seg = T(c, 1), bv = T(c, 1), ok = T(c, 1), cv = T(c, 1);
    const char *mode = o->m[1];
    if (!strcmp(o->m[0], "sync"))
        mode = o->m[1];
    else
        mode = o->m[0];
    E(c, "v_mbcnt_lo_u32_b32 %s, -1, 0", R1(lane));
    E(c, "v_mov_b32 %s, %s", R1(bv), src(c, A(c, 2), 0));
    E(c, "v_mov_b32 %s, %s", R1(cv), src(c, A(c, 3), 0));
    E(c, "v_bfe_u32 %s, %s, 8, 5", R1(seg), R1(cv));         /* segmask */
    E(c, "v_and_b32 %s, %s, %s", R1(mn), R1(lane), R1(seg)); /* minLane */
    E(c, "v_and_b32 %s, 31, %s", R1(cv), R1(cv));
    E(c, "v_bfi_b32 %s, %s, %s, %s", R1(mx), R1(seg), R1(lane), R1(cv)); /* maxLane = lane & seg | c & ~seg */
    if (!strcmp(mode, "up")) {
        E(c, "v_sub_nc_u32 %s, %s, %s", R1(j), R1(lane), R1(bv));
        E(c, "v_cmp_ge_i32 vcc_lo, %s, %s", R1(j), R1(mx));
    } else {
        if (!strcmp(mode, "down"))
            E(c, "v_add_nc_u32 %s, %s, %s", R1(j), R1(lane), R1(bv));
        else if (!strcmp(mode, "bfly"))
            E(c, "v_xor_b32 %s, %s, %s", R1(j), R1(lane), R1(bv));
        else if (!strcmp(mode, "idx")) {
            E(c, "v_and_b32 %s, 31, %s", R1(bv), R1(bv));
            E(c, "v_bfi_b32 %s, %s, %s, %s", R1(j), R1(seg), R1(mn), R1(bv));
        } else
            unsupported(c, o->buf);
        E(c, "v_cmp_le_i32 vcc_lo, %s, %s", R1(j), R1(mx));
    }
    E(c, "v_cndmask_b32 %s, %s, %s, vcc_lo", R1(j), R1(lane), R1(j));
    E(c, "v_cndmask_b32 %s, 0, 1, vcc_lo", R1(ok));
    E(c, "v_lshlrev_b32 %s, 2, %s", R1(j), R1(j));
    E(c, "ds_bpermute_b32 %s, %s, %s", R1(d), R1(j), R1(a));
    E(c, "s_waitcnt lgkmcnt(0)");
    if (p >= 0)
        E(c, "v_mov_b32 %s, %s", R1(p), R1(ok));
}

static void lower_vote(struct pg_ctx *c, const struct opn *o)
{
    int d = dst(c, A(c, 0)), s = ST(c, 1);
    const char *m = has(o, "all") ? "all" : has(o, "any") ? "any" : has(o, "uni") ? "uni" : "ballot";
    struct qop *q = &c->q[A(c, 1)];
    if (q->kind == Q_IMM)
        E(c, "s_mov_b32 %s, %s", SR(s, 1), q->v ? "exec_lo" : "0");
    else
        E(c, "v_cmp_%s_u32 %s, 0, %s", q->neg ? "eq" : "ne", SR(s, 1), R1(q->reg));
    E(c, "s_nop 4");
    if (!strcmp(m, "ballot")) {
        E(c, "v_mov_b32 %s, %s", R1(d), SR(s, 1));
        return;
    }
    if (!strcmp(m, "any"))
        E(c, "s_cmp_lg_u32 %s, 0", SR(s, 1));
    else if (!strcmp(m, "all"))
        E(c, "s_cmp_eq_u32 %s, exec_lo", SR(s, 1));
    else {
        E(c, "s_cmp_eq_u32 %s, exec_lo", SR(s, 1));
        E(c, "s_cselect_b32 %s, 1, 0", SR(s, 1));
        E(c, "s_cmp_eq_u32 %s, 0", SR(s, 1));
        E(c, "s_cselect_b32 vcc_lo, 1, 0", 0);
        unsupported(c, o->buf);
    }
    E(c, "s_cselect_b32 %s, 1, 0", SR(s, 1));
    E(c, "v_mov_b32 %s, %s", R1(d), SR(s, 1));
}

/* reductions over the active lanes, one lane at a time */
static void lower_redux(struct pg_ctx *c, const struct opn *o)
{
    int d = dst(c, A(c, 0)), a = opv(c, A(c, 1), 1), lab = newlab(c);
    const char *t = otype(o, 0), *op = o->m[1], *ins;
    int ident = 0;
    if (!strcmp(op, "add"))
        ins = "s_add_u32";
    else if (!strcmp(op, "min"))
        ins = TSIGNED(t) ? "s_min_i32" : "s_min_u32", ident = TSIGNED(t) ? 0x7fffffff : -1;
    else if (!strcmp(op, "max"))
        ins = TSIGNED(t) ? "s_max_i32" : "s_max_u32", ident = TSIGNED(t) ? (int)0x80000000 : 0;
    else if (!strcmp(op, "and"))
        ins = "s_and_b32", ident = -1;
    else if (!strcmp(op, "or"))
        ins = "s_or_b32";
    else if (!strcmp(op, "xor"))
        ins = "s_xor_b32";
    else {
        unsupported(c, o->buf);
        return;
    }
    E(c, "s_mov_b32 s38, exec_lo");
    E(c, "s_mov_b32 s37, %d", ident);
    loop0(c, lab);
    E(c, "s_ff1_i32_b32 s36, s38");
    E(c, "v_readlane_b32 s35, %s, s36", R1(a));
    E(c, "%s s37, s37, s35", ins);
    E(c, "s_lshl_b32 s36, 1, s36");
    E(c, "s_andn2_b32 s38, s38, s36");
    E(c, "s_cmp_lg_u32 s38, 0");
    loop1(c, "s_cbranch_scc1 L%d", lab);
    E(c, "v_mov_b32 %s, s37", R1(d));
}

static void lower_match(struct pg_ctx *c, const struct opn *o)
{
    const char *t = otype(o, 0);
    int d = dst(c, A(c, 0)), nd = tbits(t) == 64 ? 2 : 1, a = opv(c, A(c, 1), nd), lab = newlab(c);
    if (!has(o, "any"))
        unsupported(c, o->buf);
    E(c, "s_mov_b32 s38, exec_lo");
    E(c, "s_mov_b32 s39, exec_lo");
    loop0(c, lab);
    E(c, "s_ff1_i32_b32 s36, s38");
    E(c, "v_readlane_b32 s34, %s, s36", R(a, 0, 1));
    if (nd == 2) {
        E(c, "v_readlane_b32 s35, %s, s36", R(a, 1, 1));
        E(c, "v_cmp_eq_u64 s33, s[34:35], %s", R2(a));
    } else
        E(c, "v_cmp_eq_u32 s33, s34, %s", R1(a));
    E(c, "s_mov_b32 exec_lo, s33");
    E(c, "v_mov_b32 %s, s33", R1(d));
    E(c, "s_andn2_b32 s38, s38, s33");
    E(c, "s_mov_b32 exec_lo, s38");
    E(c, "s_cmp_lg_u32 s38, 0");
    loop1(c, "s_cbranch_scc1 L%d", lab);
    E(c, "s_mov_b32 exec_lo, s39");
}

/* printf: a record in the buffer at PG_H_PRINTF (u32 used, u32 capacity, then the records): u32 its size, u32 1,
   u64 the format (a generic address), and PG_PRINTF_ARGS bytes from the arguments' address; the host prints them
   when the work is done (cuda/hw/amd.c) */
static void lower_printf(struct pg_ctx *c)
{
    struct qop *qr = &c->q[cur->op0], *qf = &c->q[cur->op0 + 1], *qa = &c->q[cur->op0 + 2];
    int fv, av, s = kload(c, (unsigned)hid(c) + PG_H_PRINTF, 2), b = T(c, 2), o = T(c, 1), e = T(c, 1), ad = T(c, 2), h = T(c, 4), x = T(c, 4), i;
    int sc = ST(c, 1), out = newlab(c), skip = newlab(c);
    if (qf->sk != SY_PVAR || qa->sk != SY_PVAR)
        pg_fail(c, "line %d: vprintf's arguments are not .param variables", cur->line);
    fv = T(c, 2);
    av = T(c, 2);
    E(c, "v_mov_b32 %s, %s", R(fv, 0, 1), R1(c->pv[qf->si].vreg));
    E(c, "v_mov_b32 %s, %s", R(fv, 1, 1), R1(c->pv[qf->si].vreg + 1));
    E(c, "v_mov_b32 %s, %s", R(av, 0, 1), R1(c->pv[qa->si].vreg));
    E(c, "v_mov_b32 %s, %s", R(av, 1, 1), R1(c->pv[qa->si].vreg + 1));
    E(c, "s_load_dword %s, %s, 4", SR(sc, 1), SR(s, 2));
    E(c, "s_waitcnt lgkmcnt(0)");
    E(c, "v_mov_b32 %s, %s", R(b, 0, 1), SR(s, 1));
    E(c, "v_mov_b32 %s, %s", R(b, 1, 1), SR(s + 1, 1));
    E(c, "v_mov_b32 %s, %d", R1(e), 16 + PG_PRINTF_ARGS);
    E(c, "global_atomic_add %s, %s, %s, off glc", R1(o), R2(b), R1(e));
    E(c, "s_waitcnt vmcnt(0)");
    E(c, "v_add_nc_u32 %s, %d, %s", R1(e), 16 + PG_PRINTF_ARGS, R1(o));
    E(c, "v_cmp_ge_u32 vcc_lo, %s, %s", SR(sc, 1), R1(e));
    E(c, "s_and_saveexec_b32 s38, vcc_lo");
    E(c, "s_cbranch_execz L%d", out);
    E(c, "v_add_co_u32 %s, vcc_lo, %s, %s", R(ad, 0, 1), R(b, 0, 1), R1(o));
    E(c, "v_add_co_ci_u32 %s, vcc_lo, 0, %s, vcc_lo", R(ad, 1, 1), R(b, 1, 1));
    KILL(c, h);
    /* the head: the size (and the block's x, for the host's order), 1 | the thread (x y z, ten bits each) << 1,
       the format */
    E(c, "s_lshl_b32 s39, s%d, 16", PG_SWGID);
    E(c, "s_or_b32 s39, s39, %d", 16 + PG_PRINTF_ARGS);
    E(c, "v_mov_b32 %s, s39", R(h, 0, 1));
    E(c, "v_lshlrev_b32 %s, 10, v%d", R(h, 1, 1), PG_VTID + 2);
    E(c, "v_or_b32 %s, %s, v%d", R(h, 1, 1), R(h, 1, 1), PG_VTID + 1);
    E(c, "v_lshlrev_b32 %s, 10, %s", R(h, 1, 1), R(h, 1, 1));
    E(c, "v_or_b32 %s, %s, v%d", R(h, 1, 1), R(h, 1, 1), PG_VTID);
    E(c, "v_lshl_or_b32 %s, %s, 1, 1", R(h, 1, 1), R(h, 1, 1));
    E(c, "v_mov_b32 %s, %s", R(h, 2, 1), R(fv, 0, 1));
    E(c, "v_mov_b32 %s, %s", R(h, 3, 1), R(fv, 1, 1));
    E(c, "global_store_dwordx4 %s, %s, off offset:16", R2(ad), R(h, 0, 4));
    E(c, "v_cmp_ne_u64 vcc_lo, 0, %s", R(av, 0, 2));
    E(c, "s_and_saveexec_b32 s39, vcc_lo");
    E(c, "s_cbranch_execz L%d", skip);
    for (i = 0; i < PG_PRINTF_ARGS / 16; i++) {
        KILL(c, x);
        E(c, "global_load_dwordx4 %s, %s, off offset:%d", R(x, 0, 4), R(av, 0, 2), 16 * i);
        E(c, "s_waitcnt vmcnt(0)");
        E(c, "global_store_dwordx4 %s, %s, off offset:%d", R2(ad), R(x, 0, 4), 32 + 16 * i);
    }
    LAB(c, skip);
    E(c, "s_mov_b32 exec_lo, s39");
    LAB(c, out);
    E(c, "s_mov_b32 exec_lo, s38");
    E(c, "s_waitcnt_vscnt null, 0");
    if (qr->sk == SY_PVAR)
        E(c, "v_mov_b32 %s, 0", R(c->pv[qr->si].vreg, 0, 1));
}

/* bar.red: the lanes with the predicate counted in an LDS word of the kernel's own, between barriers */
static void lower_barred(struct pg_ctx *c, const struct opn *o)
{
    int d = dst(c, A(c, 0)), qq = A(c, 2), and = has(o, "and"), or = has(o, "or"), a = T(c, 1), t = T(c, 1), z = T(c, 1), x1 = newlab(c), x2 = newlab(c);
    struct qop *q = &c->q[qq];
    if (cur->nop != 3)
        unsupported(c, o->buf);
    if (!c->redslot) {
        c->lds = (c->lds + 15) & ~15u;
        c->redslot = (int)c->lds + 1;
        c->lds += 16;
    }
    E(c, "v_mov_b32 %s, %d", R1(a), c->redslot - 1);
    /* the word to 0, by thread (0, 0, 0) */
    waitall(c);
    E(c, "s_barrier");
    E(c, "v_or3_b32 %s, v%d, v%d, v%d", R1(t), PG_VTID, PG_VTID + 1, PG_VTID + 2);
    E(c, "v_cmp_eq_u32 vcc_lo, 0, %s", R1(t));
    E(c, "s_and_saveexec_b32 s39, vcc_lo");
    E(c, "s_cbranch_execz L%d", x1);
    E(c, "v_mov_b32 %s, 0", R1(z));
    E(c, "ds_write_b32 %s, %s", R1(a), R1(z));
    LAB(c, x1);
    E(c, "s_mov_b32 exec_lo, s39");
    E(c, "s_waitcnt lgkmcnt(0)");
    E(c, "s_barrier");
    /* each wave adds its lanes with the predicate (for and: without it) */
    if (q->kind == Q_IMM)
        E(c, "s_mov_b32 s38, %s", (q->v != 0) != and ? "exec_lo" : "0");
    else
        E(c, "v_cmp_%s_u32 s38, 0, %s", (q->neg != 0) != and ? "eq" : "ne", R1(q->reg));
    E(c, "s_nop 4");
    E(c, "s_bcnt1_i32_b32 s38, s38");
    E(c, "v_mov_b32 %s, s38", R1(t));
    E(c, "s_mov_b32 s39, exec_lo");
    E(c, "s_ff1_i32_b32 s37, exec_lo");
    E(c, "s_lshl_b32 exec_lo, 1, s37");
    E(c, "s_cbranch_execz L%d", x2);
    E(c, "ds_add_u32 %s, %s", R1(a), R1(t));
    LAB(c, x2);
    E(c, "s_mov_b32 exec_lo, s39");
    E(c, "s_waitcnt lgkmcnt(0)");
    E(c, "s_barrier");
    E(c, "ds_read_b32 %s, %s", R1(t), R1(a));
    E(c, "s_waitcnt lgkmcnt(0)");
    E(c, "s_barrier");
    if (and || or) {
        E(c, "v_cmp_%s_u32 vcc_lo, 0, %s", and ? "eq" : "ne", R1(t));
        E(c, "v_cndmask_b32 %s, 0, 1, vcc_lo", R1(d));
    } else
        E(c, "v_mov_b32 %s, %s", R1(d), R1(t));
}

/* ---- the kernel ---- */
static int is_term(const char *op)
{
    return !strncmp(op, "bra", 3) || !strcmp(op, "ret") || !strcmp(op, "exit") || !strcmp(op, "trap");
}

#include "pg_mma.c"

static void lower_stmt1(struct pg_ctx *c, struct qst *s);

/* A result that is also an operand (add %r1, %r1, %r2) is written to a temporary and copied at the end: the
   sequences are free to write their result before they are done with their operands. */
static void lower_stmt(struct pg_ctx *c, struct qst *s)
{
    struct qop *d0 = s->nop > 1 ? &c->q[s->op0] : 0;
    const char *op = s->op;
    int j, end, k, r, nd, tmp, alias = 0;
    if (!d0 || d0->kind != Q_REG || !strncmp(op, "mov", 3) || !strncmp(op, "ld.", 3) || !strncmp(op, "ldu.", 4) || !strncmp(op, "cvta", 4)) {
        lower_stmt1(c, s);
        return;
    }
    r = d0->reg;
    end = s->op0 + 1;
    for (k = 1; k < s->nop; k++)
        end += c->q[end].kind == Q_VEC ? 1 + c->q[end].n : 1;
    for (j = s->op0 + 1; j < end; j++)
        if ((c->q[j].kind == Q_REG || c->q[j].kind == Q_MEM) && (c->q[j].reg == r || c->q[j].reg2 == r))
            alias = 1;
    if (!alias) {
        lower_stmt1(c, s);
        return;
    }
    nd = c->vr[r].nd;
    tmp = pg_newvreg(c, c->vr[r].kind);
    c->q[s->op0].reg = tmp;
    lower_stmt1(c, s);
    c->q[s->op0].reg = r;
    for (k = 0; k < nd; k++)
        E(c, "v_mov_b32 %s, %s", R(r, k, 1), R(tmp, k, 1));
}

static void lower_stmt1(struct pg_ctx *c, struct qst *s)
{
    struct opn o;
    const char *b;
    opsplit(s->op, &o);
    b = o.base;
    if (!strcmp(b, "mov"))
        lower_mov(c, &o);
    else if (!strcmp(b, "ld") || !strcmp(b, "ldu"))
        ld_st(c, &o, 1);
    else if (!strcmp(b, "st"))
        ld_st(c, &o, 0);
    else if (!strcmp(b, "add") || !strcmp(b, "sub") || !strcmp(b, "mul") || !strcmp(b, "mad") || !strcmp(b, "fma") || !strcmp(b, "div") || !strcmp(b, "rem") ||
             !strcmp(b, "neg") || !strcmp(b, "abs") || !strcmp(b, "min") || !strcmp(b, "max") || !strcmp(b, "mul24") || !strcmp(b, "mad24"))
        lower_arith(c, &o);
    else if (!strcmp(b, "and") || !strcmp(b, "or") || !strcmp(b, "xor"))
        logic(c, !strcmp(b, "and") ? "v_and_b32" : !strcmp(b, "or") ? "v_or_b32" : "v_xor_b32", otype(&o, 0));
    else if (!strcmp(b, "shl") || !strcmp(b, "shr"))
        shift(c, b, otype(&o, 0));
    else if (!strcmp(b, "not") || !strcmp(b, "popc") || !strcmp(b, "clz") || !strcmp(b, "brev") || !strcmp(b, "bfe") || !strcmp(b, "bfi") || !strcmp(b, "prmt") ||
             !strcmp(b, "shf") || !strcmp(b, "copysign") || !strcmp(b, "bfind"))
        lower_bits(c, &o);
    else if (!strcmp(b, "cvt"))
        lower_cvt(c, &o);
    else if (!strcmp(b, "cvta")) {
        int d = dst(c, A(c, 0)), nd = c->vr[d].nd;
        int qs = A(c, 1);
        if (has(&o, "to")) {
            if (has(&o, "shared")) {
                E(c, "v_mov_b32 %s, %s", R(d, 0, 1), src(c, qs, 0));
                if (nd > 1)
                    E(c, "v_mov_b32 %s, 0", R(d, 1, 1));
            } else {
                int k;
                for (k = 0; k < nd; k++)
                    E(c, "v_mov_b32 %s, %s", R(d, k, 1), src(c, qs, k));
            }
        } else if (has(&o, "shared")) {
            E(c, "v_mov_b32 %s, %s", R(d, 0, 1), src(c, qs, 0));
            E(c, "v_mov_b32 %s, s%d", R(d, 1, 1), PG_SAPER + 1);
        } else {
            int k;
            if (c->q[qs].kind == Q_SYM) {
                symaddr(c, &c->q[qs], d, nd);
                return;
            }
            for (k = 0; k < nd; k++)
                E(c, "v_mov_b32 %s, %s", R(d, k, 1), src(c, qs, k));
        }
    } else if (!strcmp(b, "setp"))
        lower_setp(c, &o);
    else if (!strcmp(b, "selp"))
        lower_selp(c, &o);
    else if (!strcmp(b, "sqrt") || !strcmp(b, "rsqrt") || !strcmp(b, "rcp") || !strcmp(b, "ex2") || !strcmp(b, "lg2") || !strcmp(b, "sin") || !strcmp(b, "cos") ||
             !strcmp(b, "tanh") || !strcmp(b, "testp"))
        lower_math(c, &o);
    else if (!strcmp(b, "atom"))
        lower_atom(c, &o, 0);
    else if (!strcmp(b, "red"))
        lower_atom(c, &o, 1);
    else if (!strcmp(b, "bar") || !strcmp(b, "barrier")) {
        if (has(&o, "warp")) {
            waitall(c);
            return;
        }
        if (has(&o, "red")) {
            lower_barred(c, &o);
            return;
        }
        if (has(&o, "arrive") || cur->nop > 1)
            unsupported(c, o.buf);
        waitall(c);
        E(c, "s_barrier");
        E(c, "buffer_gl0_inv");
    } else if (!strcmp(b, "membar") || !strcmp(b, "fence")) {
        waitall(c);
        if (!has(&o, "cta")) {
            E(c, "buffer_gl0_inv");
            E(c, "buffer_gl1_inv");
        }
    } else if (!strcmp(b, "shfl"))
        lower_shfl(c, &o);
    else if (!strcmp(b, "vote"))
        lower_vote(c, &o);
    else if (!strcmp(b, "activemask"))
        E(c, "v_mov_b32 %s, exec_lo", R1(dst(c, A(c, 0))));
    else if (!strcmp(b, "redux"))
        lower_redux(c, &o);
    else if (!strcmp(b, "match"))
        lower_match(c, &o);
    else if (!strcmp(b, "cp")) {
        if (has(&o, "commit_group") || has(&o, "wait_group") || has(&o, "wait_all"))
            return;
        if (has(&o, "async")) { /* synchronous: a load and a store */
            int qd = A(c, 0), qs = A(c, 1), n = (int)c->q[A(c, 2)].v, v, k;
            long long so, dof;
            int sa = maddr(c, qs, SP_GLOBAL, &so, -2048, 2047 - 16), da = maddr(c, qd, SP_SHARED, &dof, 0, 65535 - 16);
            v = T(c, n >= 4 ? n / 4 : 1);
            KILL(c, v);
            if (cur->nop > 3) { /* the bytes to copy (the rest zeros) */
                int ss = opv(c, A(c, 3), 1), rem = T(c, 1), m = T(c, 1), out = newlab(c);
                if (n < 4)
                    unsupported(c, "cp.async of fewer than 4 bytes with a source size");
                for (k = 0; k < n / 4; k++)
                    E(c, "v_mov_b32 %s, 0", R(v, k, 1));
                E(c, "v_cmp_ne_u32 vcc_lo, 0, %s", R1(ss));
                E(c, "s_and_saveexec_b32 s39, vcc_lo");
                E(c, "s_cbranch_execz L%d", out);
                E(c, "%s %s, %s, off offset:%d", gname(SP_GLOBAL, 1, n, 0), R(v, 0, n / 4), R2(sa), (int)so);
                E(c, "s_waitcnt vmcnt(0)");
                LAB(c, out);
                E(c, "s_mov_b32 exec_lo, s39");
                for (k = 0; k < n / 4; k++) {
                    E(c, "v_sub_nc_u32 %s, %s, %d", R1(rem), R1(ss), 4 * k);
                    E(c, "v_med3_i32 %s, %s, 0, 4", R1(rem), R1(rem));
                    E(c, "v_lshlrev_b32 %s, 3, %s", R1(m), R1(rem));
                    E(c, "v_bfm_b32 %s, %s, 0", R1(m), R1(m));
                    E(c, "v_cmp_eq_u32 vcc_lo, 4, %s", R1(rem));
                    E(c, "v_cndmask_b32 %s, %s, -1, vcc_lo", R1(m), R1(m));
                    E(c, "v_and_b32 %s, %s, %s", R(v, k, 1), R(v, k, 1), R1(m));
                }
            } else {
                E(c, "%s %s, %s, off offset:%d", gname(SP_GLOBAL, 1, n, 0), R(v, 0, n >= 4 ? n / 4 : 1), R2(sa), (int)so);
                E(c, "s_waitcnt vmcnt(0)");
            }
            E(c, "%s %s, %s offset:%d", dname(0, n, 0), R1(da), R(v, 0, n >= 4 ? n / 4 : 1), (int)dof);
            (void)k;
            return;
        }
        unsupported(c, o.buf);
    } else if (!strcmp(b, "prefetch") || !strcmp(b, "prefetchu") || !strcmp(b, "pmevent") || !strcmp(b, "nanosleep") || !strcmp(b, "discard") ||
               !strcmp(b, "applypriority") || !strcmp(b, "createpolicy"))
        ; /* (hints) */
    else if (!strcmp(b, "brkpt"))
        ;
    else if (!strcmp(b, "vprintf"))
        lower_printf(c);
    else if (!strcmp(b, "mma"))
        lower_mma(c, &o);
    else if (!strcmp(b, "ldmatrix"))
        lower_ldmatrix(c, &o);
    else if (!strcmp(b, "movmatrix"))
        lower_movmatrix(c, &o);
    else
        unsupported(c, o.buf);
}

/* A loop's blocks together, right after its header, in the order rank_blocks gave them. Reverse postorder alone puts a
   loop's way back (the latch) and its exit in either order: with the exit first, the lanes that left the loop ran what
   follows it (a warp shuffle, a bar.sync) while the others still waited at the latch. Each block's key is the ranks of
   the headers of the loops around it, the outermost first, then its own: sorted by it, a loop's blocks follow its header
   with nothing between, and every edge but a loop's way back still goes forward (a loop is entered at its header). */
static int *lkeys;   /* (for the sort: block b's key at lkeys + b * lkw, -1 padded) */
static int lkw;
static int key_cmp(const void *x, const void *y)
{
    const int *a = lkeys + *(const int *)x * lkw, *b = lkeys + *(const int *)y * lkw;
    int i;
    for (i = 0; i < lkw; i++)
        if (a[i] != b[i])
            return a[i] < b[i] ? -1 : 1;
    return 0;
}
static void loops_contiguous(struct pg_ctx *c, const int *succ)
{
    int n = c->nblk, b, k, i, depth = 0, nback = 0;
    int *npred = (int *)calloc((size_t)n + 1, sizeof(int)), *pred, *pbeg = (int *)calloc((size_t)n + 1, sizeof(int));
    int *nest = (int *)calloc((size_t)n, sizeof(int)), *in = (int *)malloc((size_t)n * sizeof(int));
    int *work = (int *)malloc((size_t)n * sizeof(int)), *ord = (int *)malloc((size_t)n * sizeof(int));
    int **hdr = (int **)calloc((size_t)n, sizeof(int *)), *nh = (int *)calloc((size_t)n, sizeof(int));
    /* predecessors */
    for (b = 0; b < n; b++)
        for (k = 0; k < 2; k++)
            if (succ[2 * b + k] >= 0)
                npred[succ[2 * b + k]]++;
    for (b = 0; b < n; b++)
        pbeg[b + 1] = pbeg[b] + npred[b];
    pred = (int *)malloc((size_t)pbeg[n] * sizeof(int) + 1);
    memset(npred, 0, (size_t)n * sizeof(int));
    for (b = 0; b < n; b++)
        for (k = 0; k < 2; k++)
            if (succ[2 * b + k] >= 0) {
                int t = succ[2 * b + k];
                pred[pbeg[t] + npred[t]++] = b;
            }
    /* each way back t -> h (h not after t): its loop, h and what reaches t without passing h */
    for (b = 0; b < n; b++)
        for (k = 0; k < 2; k++) {
            int h = succ[2 * b + k], top = 0, j;
            if (h < 0 || c->rank[h] > c->rank[b])
                continue;
            nback++;
            for (j = 0; j < n; j++)
                in[j] = 0;
            in[h] = 1;
            if (!in[b])
                in[b] = 1, work[top++] = b;
            while (top > 0) {
                int v = work[--top];
                for (j = pbeg[v]; j < pbeg[v + 1]; j++)
                    if (!in[pred[j]])
                        in[pred[j]] = 1, work[top++] = pred[j];
            }
            for (j = 0; j < n; j++)
                if (in[j]) {
                    int q, dup = 0;
                    for (q = 0; q < nh[j]; q++)
                        dup |= hdr[j][q] == c->rank[h];
                    if (dup)
                        continue;
                    hdr[j] = (int *)realloc(hdr[j], (size_t)(nh[j] + 1) * sizeof(int));
                    hdr[j][nh[j]++] = c->rank[h];
                    if (nh[j] > depth)
                        depth = nh[j];
                }
        }
    if (nback) {
        lkw = depth + 1;
        lkeys = (int *)malloc((size_t)n * lkw * sizeof(int));
        for (b = 0; b < n; b++) {
            int *key = lkeys + b * lkw, q, r;
            /* the headers' ranks, outermost (smallest) first, then the block's own */
            for (q = 1; q < nh[b]; q++)
                for (r = q; r > 0 && hdr[b][r - 1] > hdr[b][r]; r--) {
                    int t = hdr[b][r];
                    hdr[b][r] = hdr[b][r - 1], hdr[b][r - 1] = t;
                }
            for (q = 0; q < lkw; q++)
                key[q] = q < nh[b] ? hdr[b][q] : -1;
            key[nh[b]] = c->rank[b];
            for (q = nh[b] + 1; q < lkw; q++)
                key[q] = -1;
            ord[b] = b;
        }
        qsort(ord, (size_t)n, sizeof(int), key_cmp);
        for (i = 0; i < n; i++)
            c->rank[ord[i]] = i;
        free(lkeys);
        lkeys = 0;
    }
    for (b = 0; b < n; b++)
        free(hdr[b]);
    free(hdr), free(nh), free(npred), free(pbeg), free(pred), free(nest), free(in), free(work), free(ord);
}

/* The order the dispatcher runs waiting blocks in: reverse postorder, so that every block runs after the blocks
   that lead to it (but by a loop's way back). The lanes that went different ways meet again before a block runs:
   a bar.sync after an if is reached by all of them at once, not once per way. */
static void rank_blocks(struct pg_ctx *c, const int *sblk)
{
    int n = c->nblk, i, b, top = 0, next;
    int *succ = (int *)malloc((size_t)n * 2 * sizeof(int)), *last = (int *)malloc((size_t)n * sizeof(int));
    int *stk = (int *)malloc((size_t)n * sizeof(int)), *it = (int *)calloc((size_t)n, sizeof(int)), *seen = (int *)calloc((size_t)n, sizeof(int));
    for (b = 0; b < n; b++)
        last[b] = -1, succ[2 * b] = succ[2 * b + 1] = -1;
    for (i = 0; i < c->nst; i++)
        if (c->st[i].kind == 1)
            last[sblk[i]] = i;
    succ[0] = 1 < n ? 1 : -1;
    for (b = 1; b < n; b++) {
        struct qst *s = last[b] >= 0 ? &c->st[last[b]] : 0;
        int nx = b + 1 < n ? b + 1 : -1;
        if (s && is_term(s->op)) {
            if (!strncmp(s->op, "bra", 3) && c->q[s->op0].kind == Q_LAB)
                succ[2 * b] = c->labblk[c->q[s->op0].si];
            if (s->guard >= 0)
                succ[2 * b + 1] = nx;
        } else
            succ[2 * b] = nx;
    }
    c->rank = (int *)malloc((size_t)n * sizeof(int));
    next = n;
    /* postorder, numbered from the end */
    stk[top++] = 0;
    seen[0] = 1;
    while (top > 0) {
        b = stk[top - 1];
        if (it[b] < 2) {
            int s = succ[2 * b + it[b]++];
            if (s >= 0 && !seen[s]) {
                seen[s] = 1;
                stk[top++] = s;
            }
            continue;
        }
        c->rank[b] = --next;
        top--;
    }
    /* (blocks nothing leads to: after the rest) */
    {
        int r = 0;
        for (b = 0; b < n; b++)
            if (seen[b])
                c->rank[b] -= next;
        r = n - next;
        for (b = 0; b < n; b++)
            if (!seen[b])
                c->rank[b] = r++;
    }
    loops_contiguous(c, succ);
    free(succ), free(last), free(stk), free(it), free(seen);
}

/* the dispatcher to go to after block b, whose lanes went to s1 and s2 (-1 none): the first of them or the
   block after b (in the dispatcher's order) */
static int after(struct pg_ctx *c, int b, int s1, int s2)
{
    int j = c->rank[b] + 1;
    if (s1 >= 0 && c->rank[s1] < j)
        j = c->rank[s1];
    if (s2 >= 0 && c->rank[s2] < j)
        j = c->rank[s2];
    return j;
}

void pg_lower(struct pg_ctx *c)
{
    int i, nb = 1, k;
    int *sblk = (int *)malloc((size_t)(c->nst + 1) * sizeof(int));
    c->labblk = (int *)malloc((size_t)(c->nlab + 1) * sizeof(int));
    for (i = 0; i < c->nlab; i++)
        c->labblk[i] = -1;
    /* the blocks: 0 the prologue, then from each label and after each branch */
    for (i = 0; i < c->nst; i++) {
        struct qst *s = &c->st[i];
        if (s->kind == 2 && i > 0 && !(c->st[i - 1].kind == 2) && !(c->st[i - 1].kind == 1 && is_term(c->st[i - 1].op)))
            nb++;
        else if (i == 0)
            ;
        else if (c->st[i - 1].kind == 1 && is_term(c->st[i - 1].op))
            nb++;
        sblk[i] = nb;
        if (s->kind == 2)
            c->labblk[s->lab] = nb;
    }
    c->nblk = nb + 1;
    c->bsucc = (int *)malloc((size_t)c->nblk * 2 * sizeof(int));
    for (i = 0; i < 2 * c->nblk; i++)
        c->bsucc[i] = -1;
    rank_blocks(c, sblk);
    c->nmaskv = (c->nblk + c->t->wave - 1) / c->t->wave;
    c->nmlab = c->nlab + 2 * c->nblk + 2;
    c->lbase = -1;
    c->sbase = -1;
    c->nptxv = c->nvr;
    c->sround = PG_ST;
    /* the prologue */
    c->curblk = 0;
    E(c, "s_mov_b32 s%d, exec_lo", PG_SMASK);
    E(c, "s_mov_b32 exec_lo, -1");
    for (k = 0; k < c->nmaskv; k++)
        E(c, "v_mov_b32 v%d, 0", PG_VMASK + k);
    E(c, "s_mov_b32 exec_lo, s%d", PG_SMASK);
    {
        char mv[8];
        int l = masklane(c, 1, mv);
        E(c, "v_writelane_b32 %s, s%d, %d", mv, PG_SMASK, l);
    }
    E(c, "s_mov_b64 s[%d:%d], src_shared_base", PG_SAPER, PG_SAPER + 1);
    if (c->uses_local || c->spill) {
        /* the thread's local memory: base + (its index in the grid) * frame */
        int s = ST(c, 8), s2 = ST(c, 2), t = T(c, 1);
        unsigned h = (unsigned)hid(c);
        E(c, "s_load_dwordx8 %s, s[0:1], 0x%x", SR(s, 8), h);      /* ntid xyz, nctaid xyz, frame, dynlds */
        E(c, "s_load_dwordx2 %s, s[0:1], 0x%x", SR(s2, 2), h + 32); /* local */
        E(c, "s_waitcnt lgkmcnt(0)");
        c->lbase = T(c, 2);
        /* (s36 s37: scalars) block linear = (z * ny + y) * nx + x; times the threads of a block */
        E(c, "s_mul_i32 s36, s%d, %s", PG_SWGID + 2, SR(s + 4, 1));
        E(c, "s_add_u32 s36, s36, s%d", PG_SWGID + 1);
        E(c, "s_mul_i32 s36, s36, %s", SR(s + 3, 1));
        E(c, "s_add_u32 s36, s36, s%d", PG_SWGID);
        E(c, "s_mul_i32 s37, %s, %s", SR(s, 1), SR(s + 1, 1));
        E(c, "s_mul_i32 s37, s37, %s", SR(s + 2, 1));
        E(c, "s_mul_i32 s36, s36, s37");
        E(c, "v_mul_lo_u32 %s, v%d, %s", R1(t), PG_VTID + 2, SR(s + 1, 1));
        E(c, "v_add_nc_u32 %s, %s, v%d", R1(t), R1(t), PG_VTID + 1);
        E(c, "v_mul_lo_u32 %s, %s, %s", R1(t), R1(t), SR(s, 1));
        E(c, "v_add_nc_u32 %s, %s, v%d", R1(t), R1(t), PG_VTID);
        E(c, "v_add_nc_u32 %s, s36, %s", R1(t), R1(t));
        E(c, "v_mad_u64_u32 %s, null, %s, %s, %s", R2(c->lbase), R1(t), SR(s + 6, 1), SR(s2, 2));
        if (c->spill) { /* the registers' memory: after the frame's variables (pg_finish makes the frame larger) */
            c->sfirst = (c->frame + 15) & ~15u;
            c->sbase = T(c, 2);
            E(c, "v_add_co_u32 %s, vcc_lo, 0x%x, %s", R(c->sbase, 0, 1), c->sfirst + 2048, R(c->lbase, 0, 1));
            E(c, "v_add_co_ci_u32 %s, vcc_lo, 0, %s, vcc_lo", R(c->sbase, 1, 1), R(c->lbase, 1, 1));
        }
    }
    E(c, "s_branch L%d", dlab(c, after(c, 0, 1, -1)));
    c->bsucc[0] = 1;
    /* the blocks */
    {
        int b = 0, open = 0;
        for (i = 0; i <= c->nst; i++) {
            struct qst *s = i < c->nst ? &c->st[i] : 0;
            int nbk = i < c->nst ? sblk[i] : -1;
            if (nbk != b) {
                /* the end of block b (falling through) */
                if (b > 0 && open) {
                    int nx = b + 1 < c->nblk ? b + 1 : -1;
                    if (nx >= 0) {
                        addmask(c, nx, "exec_lo");
                        c->bsucc[2 * b] = nx;
                    }
                    waitall(c);
                    E(c, "s_branch L%d", dlab(c, after(c, b, nx, -1)));
                }
                if (!s)
                    break;
                b = nbk;
                open = 1;
                c->curblk = b;
                LAB(c, blab(c, b));
                {
                    char mv[8];
                    int l = masklane(c, b, mv);
                    E(c, "s_mov_b32 exec_lo, s%d", PG_SMASK);
                    E(c, "v_writelane_b32 %s, 0, %d", mv, l);
                }
            }
            if (s->kind == 2)
                continue;
            cur = s;
            if (is_term(s->op)) {
                int nx = b + 1 < c->nblk ? b + 1 : -1, tg = -1, j;
                if (!strncmp(s->op, "bra", 3)) {
                    struct qop *q = &c->q[s->op0];
                    if (q->kind != Q_LAB)
                        pg_fail(c, "line %d: a branch to what is not a label", s->line);
                    tg = c->labblk[q->si];
                    if (tg < 0)
                        pg_fail(c, "internal: a label without a block");
                } else if (!strcmp(s->op, "trap")) {
                    /* the lanes that trap say so (a word of the printf buffer's head: the host makes the launch
                       fail) and are gone */
                    int sb = kload(c, (unsigned)hid(c) + PG_H_PRINTF, 2), pv = T(c, 2), one = T(c, 1), x = newlab(c);
                    E(c, "s_mov_b32 s39, exec_lo");
                    if (s->guard >= 0) {
                        E(c, "v_cmp_%s_u32 vcc_lo, 0, %s", s->gneg ? "eq" : "ne", R1(s->guard));
                        E(c, "s_and_b32 exec_lo, exec_lo, vcc_lo");
                    }
                    E(c, "s_cbranch_execz L%d", x);
                    E(c, "v_mov_b32 %s, %s", R(pv, 0, 1), SR(sb, 1));
                    E(c, "v_mov_b32 %s, %s", R(pv, 1, 1), SR(sb + 1, 1));
                    E(c, "v_mov_b32 %s, 1", R1(one));
                    E(c, "global_store_dword %s, %s, off offset:8", R2(pv), R1(one));
                    LAB(c, x);
                    E(c, "s_mov_b32 exec_lo, s39");
                }
                if (s->guard >= 0) {
                    /* lanes with the guard go: to tg (or out); the others on to nx */
                    E(c, "v_cmp_%s_u32 vcc_lo, 0, %s", s->gneg ? "eq" : "ne", R1(s->guard));
                    E(c, "s_and_b32 vcc_lo, vcc_lo, exec_lo");
                    if (tg >= 0)
                        addmask(c, tg, "vcc_lo");
                    if (nx >= 0) {
                        E(c, "s_andn2_b32 vcc_lo, exec_lo, vcc_lo");
                        addmask(c, nx, "vcc_lo");
                    }
                    c->bsucc[2 * b] = tg;
                    c->bsucc[2 * b + 1] = nx;
                } else if (tg >= 0) {
                    addmask(c, tg, "exec_lo");
                    c->bsucc[2 * b] = tg;
                    nx = -1;
                } else
                    nx = -1;
                waitall(c);
                /* the first block with lanes: one of the successors, or one after this (every block with lanes
                   waiting comes after the one that runs: it is always the first) */
                j = after(c, b, tg, nx);
                E(c, "s_branch L%d", dlab(c, j));
                open = 0; /* (the next statement begins a block) */
                continue;
            }
            if (s->guard >= 0) {
                E(c, "v_cmp_%s_u32 vcc_lo, 0, %s", s->gneg ? "eq" : "ne", R1(s->guard));
                E(c, "s_and_saveexec_b32 s%d, vcc_lo", PG_SEXEC);
                c->eflag |= MF_GUARD;
                lower_stmt(c, s);
                c->eflag &= ~MF_GUARD;
                E(c, "s_mov_b32 exec_lo, s%d", PG_SEXEC);
            } else {
                /* a result of more than one dword, written a dword at a time: all of it is new (unless it is also
                   read: then it is a use too) */
                struct qop *d0 = s->nop > 0 ? &c->q[s->op0] : 0;
                if (d0 && d0->kind == Q_REG && c->vr[d0->reg].nd > 1) {
                    int j, n = c->nq, end = s->op0 + 1, used = 0, k2;
                    for (k2 = 1; k2 < s->nop; k2++)
                        end += c->q[end].kind == Q_VEC ? 1 + c->q[end].n : 1;
                    (void)n;
                    for (j = s->op0 + 1; j < end; j++)
                        if ((c->q[j].kind == Q_REG || c->q[j].kind == Q_MEM) && (c->q[j].reg == d0->reg || c->q[j].reg2 == d0->reg))
                            used = 1;
                    if (!used)
                        KILL(c, d0->reg);
                }
                lower_stmt(c, s);
            }
        }
    }
    /* the dispatcher: D_b runs the first block from b with lanes */
    c->curblk = -1;
    for (i = 1; i < c->nblk; i++) {
        char mv[8];
        int l;
        for (k = 1; k < c->nblk && c->rank[k] != i; k++)
            ;
        l = masklane(c, k, mv);
        LAB(c, dlab(c, i));
        E(c, "v_readlane_b32 s%d, %s, %d", PG_SMASK, mv, l);
        E(c, "s_cmp_lg_u32 s%d, 0", PG_SMASK);
        E(c, "s_cbranch_scc1 L%d", blab(c, k));
    }
    LAB(c, dlab(c, c->nblk));
    E(c, "s_endpgm");
    free(sblk);
}

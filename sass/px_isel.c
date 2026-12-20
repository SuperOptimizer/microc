/* px_isel.c - instruction selection: a parsed PTX function (px.h) into sm_120 instructions, as assembler text
 * with virtual registers.
 *
 * The reference is what ptxas -O0 makes of each kind of statement (gen/isel_probe.py). An instruction is
 * written as nvdisasm writes it, with operands numbered into the instruction's own list: "$0", "$1" ... stand
 * for the register of operand 0, 1, ...; "$0h" for the upper half of a 64-bit one. Each operand says which
 * virtual register it is, whether the instruction writes it, and how many 32-bit registers it takes (a 64-bit
 * value is two that follow each other, the lower one even: IADD.64 names only the lower).
 *
 * Virtual registers: PTX register i of a function is virtual register i (kind and width from its .reg), and
 * temporaries follow. Predicates are virtual registers of kind PX_R_PRED and print as P<n>.
 *
 * What is not selected yet makes px_isel fail with the statement in *err: nothing is passed over.
 *
 * What ptxas does, read off its output for probes (CUDA 13, sm_120a; each on one or two modules only):
 * - A kernel begins LDC R1, c[0x0][0x37c] (the stack pointer); with a frame of n bytes (.local) IADD R1, R1, -n
 *   follows, and at -O0 a check against SR_LMEMHIOFF that traps. %SPL is R1; ld.local / st.local of [%SPL+k]
 *   are LDL / STL [R1+k]. A generic pointer to local memory (cvta.local) is R1 with an upper half of 0 plus the
 *   64-bit value at c[0x0][0x2f8]; LDL / STL of such a pointer take its lower half.
 * - Parameters: c[0x0][0x380 + offset], each at a multiple of its size. %ntid at c[0x0][0x360..], %nctaid at
 *   0x370.. (not yet confirmed by a probe), the descriptor of global memory at c[0x0][0x358] (64 bits, into a
 *   pair of uniform registers: desc[UR4]).
 * - Shared variables: declared order, each aligned, from 0x400 (.nv.reservedSmem.cap); the address is
 *   LEA R, SR_CgaCtaId, offset, 0x18. cvta.shared: the upper half is S2R SR_SWINHI.
 * - Global variables: their addresses stand in constant bank 4 (.nv.constant4, one 64-bit word each with a
 *   relocation): LDC.64 R, c[0x4][8 * n]. Constants (.const): bank 3 holds their bytes, ld.const is
 *   LDC R, c[0x3][R + offset]; a constant's address is its offset in the bank.
 * - A call: ptxas puts a copy of the callee in the caller's section ($caller$callee), passes arguments and
 *   the return address in registers it chooses per callee (MOV R4, <return pc>; CALL.REL.NOINC; the callee ends
 *   RET.REL.NODEC R4). Nothing fixed to be compatible with: the convention is ours to choose.
 * - Collectives at -O3: SHFL.BFLY PT, Rd, Rs, 0x<lane>, 0x<clamp> with immediates; WARPSYNC.COLLECTIVE /
 *   ENDCOLLECTIVE stand around some of them (when, is not worked out yet).
 * - The numeric lowering of div.approx.f32, div.s32 / rem.s32 and the like is a sequence, and -O0's is not
 *   -O3's: ufsm's results must be those of ptxas -O3, so these wait until that sequence is read. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "px.h"
#include "px_isel.h"
#include "px_asm.h"
#include "sched.h"
#include "roles.h"

/* What differs on Ampere and Ada (sm_80 .. sm_89; docs/sass-ampere-ada.md, read off ptxas's code for them): the
   parameters stand from 0x160 in bank 0, %ntid at 0x0, %nctaid at 0xc, the generic windows of shared and
   local memory are 64-bit bases at 0x18 and 0x20 (added to an address and taken off it), the stack pointer
   at 0x28, the dynamic shared memory's size at 0x2c, the base of bank 3 at 0x50; shared variables from 0
   (nothing reserved below them, no block number in the address); no clusters. The rest of the instructions
   are sm_120's here and px_sm8x.c makes them the target's at the end. */
#define PX_CB0 (SASS_SM8X ? 0x160L : 0x380L)

struct is {
    const struct px_module *m;
    const struct px_func *f;
    struct px_mfunc *o;
    int capi, capv, capl;
    char err[400];
    int bad;
    int surveyed; /* (the statement being selected has been reported) */
    /* the function being selected: the kernel, or a function called from it, whose statements stand in
       place of the call (its registers from rb, its labels from lb, its local variables from fb in the frame) */
#define PX_NBIND 2048
    int rb, lb, depth, retlab, tmp0;
    long fb, top;
    struct bind {
        const char *name;
        long off, sz; /* (sz: of a declaration in a body, else 0) */
    } bind[PX_NBIND]; /* .param variables and the function's own parameters: their places in the frame */
    int nbind;
    const struct px_func *stack[12];
    int shb, shused; /* the register that holds where the block's shared memory begins (set once, at the
                        function's start), and whether an address was made from it */
    int *pkof; /* of each register of f: the pack it is in + 1, or 0 (packs) */
    int selmax; /* scale selectors that get a uniform register of their own; the next one is set in front of each product */
    int *fuse; /* of each statement of f: -1 a product that goes into the sums that use it, n + 1 a sum that
                  takes the product of statement n, 0 neither (fusion) */
    int *mshl; /* of each statement: -1 a 64-bit product by a number that the shift after it takes, n + 1 that shift,
                  the product of statement n (mshl_plan) */
};

static void body(struct is *s);

/* a value handed to the emitter */
struct val {
    int kind; /* 0 a virtual register, 1 an integer, 2 the zero register */
    int pack; /* the register stands for its whole pack (the number of the pack + 1) */
    int v;
    px_u64 imm;
};

void (*px_isel_survey)(const struct px_func *f, const struct px_stmt *st, const char *why);
long (*px_isel_gslot)(const char *name);
long (*px_isel_xslot)(const char *name);
int px_isel_reach;
int px_isel_nopack;
int px_isel_safe;
int px_isel_nopweb;
int px_isel_noldhoist;

/* Which order cl_reorder makes: PX_SCHEDV, else 4 (the list scheduler, cl_lsched) for a kernel with 16-bit
   matrix products - nwc's bf16 convs, 6-12% faster with it on an RTX 5060 Ti - and 3 for the rest, where it
   was 1-2% slower (fp8 store, map, the m16n8k32 fp8 products). */
/* A product of f32 multiply-adds from shared memory (no matrix instruction; 512 FMAs or more and a barrier): nwc's f32
   convs. The list scheduler for its stretches, those it keeps more alive in than the limit (the products) in the order
   of PX_SCHEDV=3: the staging loads go out together - ink3d's f32 weight gradient 23.3 -> 21.7 ms on an RTX PRO 4500
   (ptxas 17.5). PX_NOFFMALS: not. */
static const struct px_func *ff_f; /* (px_isel_ffma's function: px_isel_forget) */
int px_isel_ffma(const struct px_func *f)
{
    const struct px_func *last = ff_f;
    static int v;
    int k, nf = 0, bar = 0;
    if (f == last)
        return v;
    for (k = 0; k < f->nst; k++)
        if (f->st[k].kind == PX_S_INSN && f->st[k].name) {
            if (!strncmp(f->st[k].name, "mma.", 4) || !strncmp(f->st[k].name, "wgmma", 5) || !strncmp(f->st[k].name, "tcgen05", 7))
                break;
            nf += !strncmp(f->st[k].name, "fma.rn", 6) && strstr(f->st[k].name, ".f32") != 0;
            bar |= !strncmp(f->st[k].name, "bar.sync", 8) || !strncmp(f->st[k].name, "barrier.sync", 12);
        }
    ff_f = f;
    /* (or 64 with the block's threads stated, which hold the list scheduler to the registers of as many blocks as order 3
       has: ssl_heads' f32 GEMM, 128 FMAs a tile, its four staging loads one after the other's store in order 3 - 31 ms,
       16 so, ptxas 13) */
    v = k == f->nst && (nf >= 512 || (nf >= 64 && f->maxntid[0])) && bar && !getenv("PX_NOFFMALS");
    return v;
}
int px_isel_forcesv = -1; /* >= 0: px_isel_schedv says this (px_cc.c's one block more, in the PTX's order) */
/* PX_LSFP4=1: a function with an e2m1 (mxf4) product goes in the list order too, px_compile picking it or order 3 by
   px_pickcost as for fp8; 2: and it is made as an fp8 one is (px_isel_fp8mma: the registers its directives allow, no
   margin under .minnctapersm). 0, the default: order 3 alone, as before - nwc's mxf4 dconv had its LDSMs 8 instructions
   ahead of their products, ptxas 10 */
static int px_lsfp4(void)
{
    static int v = -1, gen = -1;
    if (v < 0 || gen != px_env_gen)
        gen = px_env_gen, v = getenv("PX_LSFP4") ? atoi(getenv("PX_LSFP4")) : 0;
    return v;
}
int px_isel_schedv(const struct px_func *f)
{
    int k;
    if (px_isel_forcesv >= 0)
        return px_isel_forcesv;
    if (getenv("PX_SCHEDV"))
        return atoi(getenv("PX_SCHEDV"));
    for (k = 0; k < f->nst; k++)
        if (f->st[k].kind == PX_S_INSN && f->st[k].name && !strncmp(f->st[k].name, "mma.", 4) &&
            (strstr(f->st[k].name, ".bf16") || strstr(f->st[k].name, ".f16") || (px_isel_fp8mma(f) && !getenv("PX_NOLSFP8")) ||
             ((strstr(f->st[k].name, ".e2m1") || strstr(f->st[k].name, "mxf4")) && px_lsfp4() >= 1)))
            return 4;
    return px_isel_ffma(f) ? 4 : 3;
}
/* a function with an fp8 (e4m3 / e5m2, plain or block-scaled) matrix product: it goes in the list order and px_compile
   makes it with the registers its directives allow, without the tries with fewer for one block more, as ptxas does.
   Order 3 and one block more had its loads 5 to 18 instructions ahead of the products, ptxas ~110. Winding infer, fp8
   decoder and head (RTX 5060 Ti): the mxf8q 48x48 conv 19.9 ms -> 16.3, mxf8 65x32 10.2 -> 9.4, 64x48 10.05 -> 9.9
   (ptxas 13.2, 8.2, 8.5). PX_NOLSFP8: not */
int px_isel_fp8mma(const struct px_func *f)
{
    int k;
    for (k = 0; k < f->nst; k++)
        if (f->st[k].kind == PX_S_INSN && f->st[k].name && !strncmp(f->st[k].name, "mma.", 4) &&
            (strstr(f->st[k].name, ".e4m3") || strstr(f->st[k].name, ".e5m2") || ((strstr(f->st[k].name, ".e2m1") || strstr(f->st[k].name, "mxf4")) && px_lsfp4() >= 2)))
            return 1;
    return 0;
}
/* the registers the list order leaves below the limit (PX_LS_MARGIN) */
static int ls_margin(const struct px_func *f)
{
    /* (only where .minnctapersm holds the registers: the mxf8 65x32 conv, one block of 128 threads, with none at 253
       did not fit and went back to order 3 - 210 registers, its LDSMs 6 ahead for 86, 10.2 ms for 9.4) */
    return getenv("PX_LS_MARGIN") ? atoi(getenv("PX_LS_MARGIN")) : !getenv("PX_NOLSFP8") && px_isel_fp8mma(f) && f->minnctapersm > 1 ? 0 : 16;
}
int px_isel_nols;   /* the list scheduler (PX_SCHEDV=4) is not used: its order did not fit the registers */
int px_isel_loopm0 = 1; /* 1: no list order margin in loops (2e525cf); 0: as elsewhere (px_compile, where that spilled) */
int px_isel_lsrmax; /* >0: the list scheduler keeps at most this many alive (px_compile: occupancy) */
int px_isel_lscut;
int px_isel_lsused; /* it was used for a stretch of the last function selected */
int px_isel_noweb;
int px_isel_nosink, px_isel_sunk;
int px_isel_wide, px_isel_widecand;
long (*px_isel_cplace)(const char *name);

static void fail(struct is *s, const char *why, const struct px_stmt *st)
{
    char line[PX_MAXLINE];
    if (s->bad)
        return;
    if (px_isel_survey && st) {
        if (!s->surveyed)
            px_isel_survey(s->f, st, why);
        s->surveyed = 1;
        return;
    }
    s->bad = 1;
    if (st) {
        px_print(s->f, st, line);
        sprintf(s->err, "%.100s: %.250s", why, line);
    } else
        sprintf(s->err, "%.300s", why);
}

static int newv(struct is *s, int kind)
{
    struct px_mfunc *o = s->o;
    if (o->nv == s->capv) {
        s->capv = s->capv ? 2 * s->capv : 256;
        o->vkind = (unsigned char *)realloc(o->vkind, (size_t)s->capv);
    }
    o->vkind[o->nv] = (unsigned char)kind;
    return o->nv++;
}

static struct px_minsn *newi(struct is *s)
{
    struct px_mfunc *o = s->o;
    if (o->ni == s->capi) {
        s->capi = s->capi ? 2 * s->capi : 256;
        o->i = (struct px_minsn *)realloc(o->i, (size_t)s->capi * sizeof *o->i);
    }
    memset(&o->i[o->ni], 0, sizeof *o->i);
    o->i[o->ni].label = -1;
    o->i[o->ni].target = -1;
    o->i[o->ni].guard = -1;
    return &o->i[o->ni++];
}

static struct val R(int v)
{
    struct val x;
    x.kind = 0;
    x.pack = 0;
    x.v = v;
    x.imm = 0;
    return x;
}

static struct val I(px_u64 imm)
{
    struct val x;
    x.kind = 1;
    x.pack = 0;
    x.v = -1;
    x.imm = imm;
    return x;
}

/* One instruction. fmt is its text; "$n" is value n of the list that follows (a register: its name; an
   integer: 0x...), "@n" the same and the instruction writes it, "$nh" / "@nh" the upper half of a 64-bit
   register, "$nq" a register used as a 64-bit address ("R4.64"). nv values follow. */
static struct px_minsn *E(struct is *s, const char *fmt, int nv, ...)
{
    struct px_minsn *mi = newi(s);
    struct val v[PX_MAXOPS];
    va_list ap;
    int k, n = 0, pk[PX_MAXOPS], pkdef[PX_MAXOPS], npk = 0;
    const char *p;
    va_start(ap, nv);
    for (k = 0; k < nv && k < PX_MAXOPS; k++)
        v[k] = va_arg(ap, struct val);
    va_end(ap);
    for (p = fmt; *p && n < PX_MTEXT - 40; p++) {
        if ((*p == '$' || *p == '@' || *p == '^' || *p == '~') && p[1] >= '0' && p[1] <= '9') {
            /* ("^": written, and the first write of a value made by parts: nothing of it is read; "~": a part
               of it is written and the rest kept) */
            int def = *p == '@' ? 1 : *p == '^' ? 2 : *p == '~' ? 3 : 0, idx = p[1] - '0', half = 0;
            p++;
            if (p[1] == 'h') {
                half = 1;
                p++;
            } else if (p[1] == 'x' || p[1] == 'y' || p[1] == 'z') { /* members 1 to 3 of a vector of four */
                half = p[1] - 'x' + 1;
                p++;
            }
            if (idx >= nv) {
                fail(s, "px_isel: a format names a value it was not given", 0);
                break;
            }
            if (v[idx].kind == 1) {
                unsigned long x = (unsigned long)(v[idx].imm & 0xffffffffUL);
                n += sprintf(mi->text + n, "0x%lx", x);
            } else if (v[idx].kind == 2) {
                n += sprintf(mi->text + n, "RZ");
            } else {
                /* "\1" <operand number> stands for the register until they are assigned */
                if (mi->nop == PX_MAXOPS) {
                    fail(s, "px_isel: too many operands", 0);
                    break;
                }
                mi->op[mi->nop].v = v[idx].v;
                mi->op[mi->nop].def = (unsigned char)def;
                mi->op[mi->nop].half = (unsigned char)half;
                if (v[idx].pack && npk < PX_MAXOPS) {
                    pk[npk] = v[idx].pack - 1;
                    pkdef[npk++] = def != 0;
                }
                mi->text[n++] = '\1';
                mi->text[n++] = (char)('0' + mi->nop);
                mi->nop++;
            }
        } else
            mi->text[n++] = *p;
    }
    mi->text[n] = 0;
    /* (the other registers of a pack that was named as a vector) */
    for (k = 0; k < npk; k++) {
        const struct px_pack *pp = &s->o->pack[pk[k]];
        int j;
        for (j = 1; j < pp->n && mi->nop < PX_MAXOPS; j++) {
            mi->op[mi->nop].v = pp->v[j];
            mi->op[mi->nop].def = (unsigned char)pkdef[k];
            mi->op[mi->nop].half = 0;
            mi->nop++;
        }
    }
    return mi;
}


/* ---- operands of a PTX statement ---- */

static const struct px_opnd *arg(struct is *s, const struct px_stmt *st, int k)
{
    /* (top-level operand k: vectors and lists count as one) */
    int i = st->op0, j;
    for (j = 0; j < k && i < st->op0 + st->nop; j++) {
        const struct px_opnd *o = &s->f->op[i];
        if (o->kind == PX_O_VEC || o->kind == PX_O_LIST) {
            int left = o->n;
            i++;
            while (left-- > 0 && i < st->op0 + st->nop) {
                const struct px_opnd *q = &s->f->op[i];
                if (q->kind == PX_O_VEC || q->kind == PX_O_LIST)
                    left += q->n;
                i++;
            }
        } else
            i++;
    }
    return i < st->op0 + st->nop ? &s->f->op[i] : 0;
}

static int nargs(struct is *s, const struct px_stmt *st)
{
    int k = 0;
    while (arg(s, st, k))
        k++;
    return k;
}

/* operand k as a value: a register, or a constant (a float constant: its bits) */
static struct val V(struct is *s, const struct px_stmt *st, int k)
{
    const struct px_opnd *o = arg(s, st, k);
    if (!o) {
        fail(s, "an operand is missing", st);
        return I(0);
    }
    if (o->kind == PX_O_REG && o->reg2 < 0 && !o->neg)
        return R(s->rb + o->reg);
    if (o->kind == PX_O_IMM || o->kind == PX_O_FIMM)
        return I(o->v);
    fail(s, "an operand of a kind not selected yet", st);
    return I(0);
}

/* the same in a register: a constant is moved into a temporary of the given kind */
static struct val VR(struct is *s, const struct px_stmt *st, int k, int kind)
{
    struct val x = V(s, st, k);
    if (x.kind == 1) {
        struct val t;
        if (kind == PX_R_B64 || kind == PX_R_F64) {
            t = R(newv(s, PX_R_B64));
            E(s, "MOV ^0, $1", 2, t, I(x.imm & 0xffffffffUL));
            E(s, "MOV @0h, $1", 2, t, I(x.imm >> 32));
            return t;
        }
        if (x.imm == 0) {
            t.kind = 2;
            t.pack = 0;
            t.v = -1;
            t.imm = 0;
            return t;
        }
        t = R(newv(s, PX_R_B32));
        E(s, "MOV @0, $1", 2, t, x);
        return t;
    }
    return x;
}

static int isimm(struct is *s, const struct px_stmt *st, int k)
{
    const struct px_opnd *o = arg(s, st, k);
    return o && (o->kind == PX_O_IMM || o->kind == PX_O_FIMM);
}

/* Whether register reg of f is written once, and by a mov of a number (*val: that number, 32 bits): the mask of a
   collective that mcc writes as "mov.b32 %r, -1" before it, a shuffle's lane and clamp ("mov.b32 %r, 8") */
/* (rc_f, ru_f: the function the tables below are of, 0 at each px_isel - a function of the next module can stand where
   one of the last stood, with as many registers: its tables are made again) */
static const struct px_func *rc_f;
static int reg_const(const struct px_func *f, int reg, unsigned long *val)
{
    const struct px_func *cf = rc_f;
    static const struct px_stmt *cst;
    static unsigned char *isc;
    static unsigned long *cv;
    static int cn;
    int i;
    if (reg < 0 || reg >= f->nreg)
        return 0;
    if (cf != f || cst != f->st || cn != f->nreg) {
        int *nd;
        free(isc);
        free(cv);
        rc_f = f, cst = f->st, cn = f->nreg;
        isc = (unsigned char *)calloc((size_t)f->nreg + 1, 1);
        cv = (unsigned long *)calloc((size_t)f->nreg + 1, sizeof *cv);
        nd = (int *)calloc((size_t)f->nreg + 1, sizeof *nd);
        for (i = 0; i < f->nst; i++) {
            const struct px_stmt *st = &f->st[i];
            int j;
            if (st->kind != PX_S_INSN || st->nop < 1)
                continue;
            if (strncmp(st->name, "st", 2) && strncmp(st->name, "br", 2) && strncmp(st->name, "bar", 3) && strncmp(st->name, "red", 3) &&
                strncmp(st->name, "cp.", 3) && strncmp(st->name, "prefetch", 8) && strncmp(st->name, "ret", 3) && strncmp(st->name, "trap", 4)) {
                const struct px_opnd *q = &f->op[st->op0];
                if (q->kind == PX_O_REG && q->reg >= 0 && q->reg < f->nreg) {
                    nd[q->reg]++;
                    if (!st->guard && st->nop == 2 && (!strcmp(st->name, "mov.b32") || !strcmp(st->name, "mov.u32") || !strcmp(st->name, "mov.s32")) &&
                        f->op[st->op0 + 1].kind == PX_O_IMM && q->reg2 < 0)
                        isc[q->reg] = 1, cv[q->reg] = (unsigned long)(f->op[st->op0 + 1].v & 0xfffffffful);
                }
                /* (any other operand that is written: vectors, pairs) */
                for (j = st->op0; j < st->op0 + st->nop; j++)
                    if (f->op[j].kind == PX_O_REG && f->op[j].reg2 >= 0 && f->op[j].reg2 < f->nreg)
                        nd[f->op[j].reg2] += 2;
                    else if ((f->op[j].kind == PX_O_VEC || f->op[j].kind == PX_O_LIST) && j == st->op0) {
                        int k;
                        for (k = 1; k <= f->op[j].n && j + k < st->op0 + st->nop; k++)
                            if (f->op[j + k].kind == PX_O_REG && f->op[j + k].reg >= 0 && f->op[j + k].reg < f->nreg)
                                nd[f->op[j + k].reg] += 2;
                    }
            }
        }
        for (i = 0; i < f->nreg; i++)
            isc[i] = isc[i] && nd[i] == 1;
        free(nd);
    }
    if (isc[reg] && val)
        *val = cv[reg];
    return isc[reg];
}

/* (PX_NOONESMASK: not looked for) */
static int reg_allones(const struct px_func *f, int reg)
{
    unsigned long v;
    return !getenv("PX_NOONESMASK") && reg_const(f, reg, &v) && v == 0xfffffffful;
}

/* operand k of st as a number where it is a register written once by a mov of one (PX_NOSHFIMM: as it is) */
static struct val V(struct is *s, const struct px_stmt *st, int k);
static struct val VC(struct is *s, const struct px_stmt *st, int k)
{
    const struct px_opnd *q = arg(s, st, k);
    unsigned long v;
    if (q && q->kind == PX_O_REG && !getenv("PX_NOSHFIMM") && reg_const(s->f, q->reg, &v))
        return I((px_u64)v);
    return V(s, st, k);
}

/* ---- the statements ---- */

/* the opcode's words: "add.ftz.f32" -> w[0] = "add", w[1] = "ftz", w[2] = "f32" */
struct opw {
    char buf[200];
    const char *w[16];
    int n;
};

static void words(const char *name, struct opw *o)
{
    char *p;
    size_t L = strlen(name);
    o->n = 0;
    if (L >= sizeof o->buf)
        L = sizeof o->buf - 1;
    memcpy(o->buf, name, L);
    o->buf[L] = 0;
    for (p = o->buf; *p && o->n < 16;) {
        o->w[o->n++] = p;
        while (*p && *p != '.')
            p++;
        if (*p)
            *p++ = 0;
    }
}

static int has(const struct opw *o, const char *w)
{
    int i;
    for (i = 1; i < o->n; i++)
        if (!strcmp(o->w[i], w))
            return 1;
    return 0;
}

static const char *last(const struct opw *o)
{
    return o->w[o->n - 1];
}

static int is64(const char *t)
{
    return !strcmp(t, "s64") || !strcmp(t, "u64") || !strcmp(t, "b64") || !strcmp(t, "f64");
}

/* The label a branch at statement from means: a name may be given again in another { } block (mcc writes "W:"
   in each loop of its own), and the one counts whose block the branch is in, the innermost such. */
static int label_of(struct is *s, const char *name, int from)
{
    const struct px_stmt *st = s->f->st;
    int i, best = -1, besto = -2, first = -1;
    for (i = 0; i < s->f->nst; i++)
        if (st[i].kind == PX_S_LABEL && !strcmp(st[i].name, name)) {
            int o, c, d;
            if (first < 0)
                first = i;
            /* (the block the label is in: from its { at o to its } at c) */
            for (o = i - 1, d = 0; o >= 0; o--)
                if (st[o].kind == PX_S_CLOSE)
                    d++;
                else if (st[o].kind == PX_S_OPEN && d-- == 0)
                    break;
            for (c = i + 1, d = 0; c < s->f->nst; c++)
                if (st[c].kind == PX_S_OPEN)
                    d++;
                else if (st[c].kind == PX_S_CLOSE && d-- == 0)
                    break;
            if ((o < 0 || (from > o && from < c)) && o > besto)
                best = i, besto = o;
        }
    if (best < 0)
        best = first;
    return best < 0 ? -1 : s->lb + best;
}

static long bound(struct is *s, const char *name)
{
    int i;
    for (i = s->nbind; i-- > 0;)
        if (!strcmp(s->bind[i].name, name))
            return s->bind[i].off;
    return -1;
}

/* a declaration ".param [.align N] .type name[count]": the name's length and place in d, the bytes; 0: not one */
static long param_decl(const char *d, const char **name, size_t *nl)
{
    const char *p = d, *q;
    long esz, cnt = 1;
    if (strncmp(p, ".param", 6))
        return 0;
    p += 6;
    if ((q = strstr(p, ".align")) != 0)
        (void)strtol(q + 6, (char **)&p, 10);
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p != '.')
        return 0;
    esz = strstr(p, "64") == p + 2 ? 8 : strstr(p, "32") == p + 2 ? 4 : strstr(p, "16") == p + 2 ? 2 : 1;
    while (*p && *p != ' ' && *p != '\t')
        p++;
    while (*p == ' ' || *p == '\t')
        p++;
    *nl = strcspn(p, "[; \t");
    *name = p;
    if (p[*nl] == '[')
        cnt = strtol(p + *nl + 1, 0, 10);
    return esz * (cnt ? cnt : 1);
}

const struct px_func *(*px_isel_find)(const char *name, const struct px_module **m);

/* the function a call names: in this module, or wherever the caller of px_isel knows one */
static const struct px_func *callee(struct is *s, const char *name, const struct px_module **m)
{
    int i;
    for (i = 0; i < s->m->nfn; i++)
        if (s->m->fn[i].defined && !strcmp(s->m->fn[i].name, name)) {
            *m = s->m;
            return &s->m->fn[i];
        }
    return px_isel_find ? px_isel_find(name, m) : 0;
}

/* the place of a parameter in the kernel's block of constants: parameters stand from 0x380 on, each at a
   multiple of its own size (confirmed on the kernels of gen/isel_probe.py's kind only) */
static long param_off(struct is *s, const char *name, long *size)
{
    long off = 0;
    int i;
    for (i = 0; i < s->f->npar; i++) {
        const struct px_param *p = &s->f->par[i];
        const char *t = p->type;
        long sz = strstr(t, "64") ? 8 : strstr(t, "32") ? 4 : strstr(t, "16") ? 2 : 1, al = p->align ? (long)p->align : sz;
        if (p->count)
            sz *= (long)p->count;
        off = (off + al - 1) / al * al;
        if (!strcmp(p->name, name)) {
            *size = sz;
            return off;
        }
        off += sz;
    }
    return -1;
}

/* Whether kernel k has the module's shared variable v: k names it, or a function that is not a kernel does
   (what calls what is not followed: such a function's variables are every kernel's). As ptxas: a kernel's shared
   memory is what it uses, not the whole module's - nwc's GEMM modules hold two kernels of 30 KB each, and each
   was given 61 KB, one block on an SM where ptxas has three. PX_SHALL: every kernel all of them (as before). */
int px_shared_used(const struct px_module *m, const struct px_func *k, const struct px_var *v)
{
    int i, j;
    if (getenv("PX_SHALL") || strstr(v->space, ".extern"))
        return 1;
    for (i = 0; i < m->nfn; i++) {
        const struct px_func *g = &m->fn[i];
        if (g->entry && strcmp(g->name, k->name))
            continue;
        for (j = 0; j < g->nop; j++)
            if ((g->op[j].kind == PX_O_SYM || g->op[j].kind == PX_O_MEM) && g->op[j].sym && !strcmp(g->op[j].sym, v->name))
                return 1;
    }
    return 0;
}

/* Where a .shared variable stands in the block's shared memory, or -1: the variables the kernel uses
   (px_shared_used) in the order they are declared, each at a multiple of its alignment, from 0x400 on (what ptxas
   reserves below: the value of its symbol .nv.reservedSmem.cap; confirmed on one module of two variables only). */
static long shared_off(struct is *s, const char *name)
{
    long off = 0, found = -1, fal = 1;
    int i, dyn = 0;
    for (i = 0; i < s->m->nvar; i++) {
        const struct px_var *v = &s->m->var[i];
        long esz = strstr(v->type, "64") ? 8 : strstr(v->type, "32") ? 4 : strstr(v->type, "16") ? 2 : 1;
        long sz = esz * (v->count ? (long)v->count : 1), al = v->align ? (long)v->align : esz;
        if (!strstr(v->space, ".shared") || !px_shared_used(s->m, s->stack[0], v))
            continue;
        if (strstr(v->space, ".extern")) {
            /* (an array whose size the launch gives: all of them begin after the ones of known size) */
            if (!strcmp(v->name, name)) {
                dyn = 1;
                fal = al;
            }
            continue;
        }
        off = (off + al - 1) / al * al;
        if (!strcmp(v->name, name))
            found = (SASS_SM8X ? 0 : 0x400) + off;
        off += sz;
    }
    if (dyn)
        return (SASS_SM8X ? 0 : 0x400) + (off + fal - 1) / fal * fal;
    return found;
}

/* Where a .local variable of the function stands in its frame, or -1; *total: the frame's size. The variables
   in the order they are declared, each at a multiple of its alignment (mcc declares one, __local_depot<n>). */
static long local_off(struct is *s, const char *name, long *total)
{
    long off = 0, at = -1;
    int i;
    for (i = 0; i < s->f->nst; i++) {
        const struct px_stmt *d = &s->f->st[i];
        const char *p, *q;
        long al = 0, esz, cnt = 1;
        size_t nl;
        if (d->kind != PX_S_DECL || strncmp(d->name, ".local", 6))
            continue;
        p = d->name + 6;
        if ((q = strstr(p, ".align")) != 0) {
            al = strtol(q + 6, (char **)&p, 10);
        }
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p != '.')
            continue;
        esz = strstr(p, "64") == p + 2 ? 8 : strstr(p, "32") == p + 2 ? 4 : strstr(p, "16") == p + 2 ? 2 : 1;
        while (*p && *p != ' ' && *p != '\t')
            p++;
        while (*p == ' ' || *p == '\t')
            p++;
        nl = strcspn(p, "[; \t");
        if (p[nl] == '[')
            cnt = strtol(p + nl + 1, 0, 10);
        if (!al)
            al = esz;
        off = (off + al - 1) / al * al;
        if (strlen(name) == nl && !strncmp(p, name, nl))
            at = off;
        off += esz * (cnt ? cnt : 1);
    }
    *total = (off + 15) / 16 * 16;
    return at;
}

static const char *sfx_ld(const char *t)
{
    /* the width suffix of a load or a store of PTX type t */
    if (!strcmp(t, "u8") || !strcmp(t, "b8"))
        return ".U8";
    if (!strcmp(t, "s8"))
        return ".S8";
    if (!strcmp(t, "u16") || !strcmp(t, "b16"))
        return ".U16";
    if (!strcmp(t, "s16"))
        return ".S16";
    if (is64(t))
        return ".64";
    return "";
}

/* A load through the non-coherent path (ld.global.nc) is LDG ... .CONSTANT, as ptxas writes it: nwc's direct conv
   kernels load their weight fragments so. PX_NONC */
static const char *nc_sfx(const struct px_stmt *st)
{
    return strstr(st->name, ".nc") && !getenv("PX_NONC") ? ".CONSTANT" : "";
}

/* The pack that a vector of registers is, member for member, or -1. */
static int packof(struct is *s, const struct px_opnd *vec)
{
    const struct px_pack *pp;
    int i, p;
    if (!s->pkof || !vec || vec->kind != PX_O_VEC || vec->n < 2 || vec[1].kind != PX_O_REG || vec[1].reg2 >= 0 || !(p = s->pkof[vec[1].reg]))
        return -1;
    pp = &s->o->pack[p - 1];
    if (pp->n != vec->n)
        return -1;
    for (i = 0; i < pp->n; i++)
        if (vec[i + 1].kind != PX_O_REG || vec[i + 1].reg2 >= 0 || vec[i + 1].neg || pp->v[i] != s->rb + vec[i + 1].reg)
            return -1;
    return p - 1;
}

/* Packs. The vectors of four or two registers that the matrix products and the loads of their fragments
   name (32-bit registers, each in one vector only: the vector named most often has them) get machine
   registers that follow each other, and the operation names them where they are: nothing is copied into a
   vector and out of it again (ptxas does the same by its allocation; a product was 14 copies here). */
static void packs(struct is *s)
{
    const struct px_func *f = s->f;
    struct tup {
        int r[4], n, cnt, ld;
    } *t = 0;
    int nt = 0, cap = 0, i, j, k, best, ld, ldv, stv;
    s->pkof = 0;
    if (px_isel_nopack || getenv("PX_NOPACK") || !f->nreg)
        return;
    for (i = 0; i < f->nst; i++) {
        const struct px_stmt *st = &f->st[i];
        /* (a plain load of four words, "ld.shared.v4.u32 {a, b, c, d}", is looked at too: where a product takes
           {a, b} or {c, d} as a fragment the four are the pack, as with ldmatrix below - ultra's weight-gradient
           kernel loads its b fragments so, and each load was four copies. One that no product takes a half of
           stays as it was. PX_NOPACKLD) */
        ld = st->kind == PX_S_INSN && !strncmp(st->name, "ld.", 3) && strstr(st->name, ".v4.") && !getenv("PX_NOPACKLD");
        /* (any other load of a vector of two or four words is a pack as well, so that the load writes the
           registers the text names: "ld.global.nc.v2.u32 {a, b}" in an arm of an if whose other arm sets a
           and b to 0 was a load into a pair and two copies out of it, and the first copy waited for the
           load right there - eight such in the staging of ultra's conv backward kernel, 12% of its stall
           samples. PX_NOPACKLDV) */
        ldv = st->kind == PX_S_INSN && !strncmp(st->name, "ld.", 3) && (strstr(st->name, ".v4.") || strstr(st->name, ".v2.")) && !getenv("PX_NOPACKLDV");
        if (ldv)
            ld = 0;
        /* (and a store of a vector of two or four words, "st.shared.v2.u32 [a], {x, y}": the values are made in the
           registers it stores from. A vector gathered for the store had each value made in a register of its own
           and copied into the upper ones, the copies only cl_coalesce's whole registers do not take: dinovol_vit's
           bf16 GEMMs pack their staging tile so, a MOV for each STS.64 where ptxas has none. To shared memory only:
           a store to global memory of values made long before (a GEMM's results in its epilogue) held them four
           together, unspillable, through the loop - ink3d's Winograd dconv read the frame 121 times a loop for 67,
           and 41 with the shared ones alone. PX_NOPACKST) */
        stv = st->kind == PX_S_INSN && !strncmp(st->name, "st.shared.", 10) && (strstr(st->name, ".v4.") || strstr(st->name, ".v2.")) && !getenv("PX_NOPACKST");
        if (st->kind != PX_S_INSN || (strncmp(st->name, "mma", 3) && strncmp(st->name, "ldmatrix", 8) && !ld && !ldv && !stv))
            continue;
        for (j = st->op0; j < st->op0 + (ld || ldv ? 1 : st->nop); j++) {
            const struct px_opnd *q = &f->op[j];
            int ok = q->kind == PX_O_VEC && (q->n == 4 || q->n == 2) && j + q->n < st->op0 + st->nop;
            for (k = 1; ok && k <= q->n; k++) {
                int x;
                ok = q[k].kind == PX_O_REG && q[k].reg2 < 0 && !q[k].neg && (f->reg[q[k].reg].kind == PX_R_B32 || f->reg[q[k].reg].kind == PX_R_F32);
                for (x = 1; ok && x < k; x++)
                    ok = q[x].reg != q[k].reg;
            }
            if (!ok)
                continue;
            for (k = 0; k < nt; k++)
                if (t[k].n == q->n && t[k].r[0] == q[1].reg && t[k].r[1] == q[2].reg && (q->n == 2 || (t[k].r[2] == q[3].reg && t[k].r[3] == q[4].reg)))
                    break;
            if (k == nt) {
                if (nt == cap) {
                    cap = cap ? 2 * cap : 64;
                    t = (struct tup *)realloc(t, (size_t)cap * sizeof *t);
                }
                t[nt].n = q->n;
                t[nt].cnt = 0;
                t[nt].ld = 1;
                for (k = 0; k < q->n; k++)
                    t[nt].r[k] = q[k + 1].reg;
                k = nt++;
            }
            t[k].cnt++;
            t[k].ld &= ld;
        }
    }
    for (k = 0; k < nt; k++)
        if (t[k].ld) { /* (named by plain loads only: of use if a product names a half of it) */
            for (j = 0; j < nt; j++)
                if (t[j].n == 2 && !t[j].ld && t[k].n == 4 &&
                    ((t[k].r[0] == t[j].r[0] && t[k].r[1] == t[j].r[1]) || (t[k].r[2] == t[j].r[0] && t[k].r[3] == t[j].r[1])))
                    break;
            if (j == nt)
                t[k].cnt = 0;
        }
    if (!nt) {
        free(t);
        return;
    }
    /* (a vector of two that is the first or the second half of a vector of four - ldmatrix loads four
       registers and each of two products takes two of them - is named where it stands in the four: the four
       are the pack. They were two packs and the load was four copies, 41 in the loop of ufsm's stride-2
       backward kernel where ptxas has 8. PX_NOPACKHALF) */
    for (k = 0; k < nt && !getenv("PX_NOPACKHALF"); k++)
        if (t[k].n == 2)
            for (j = 0; j < nt; j++)
                if (t[j].n == 4 && ((t[j].r[0] == t[k].r[0] && t[j].r[1] == t[k].r[1]) || (t[j].r[2] == t[k].r[0] && t[j].r[3] == t[k].r[1]))) {
                    t[j].cnt += t[k].cnt + 1000; /* (before any vector of two that would take its registers) */
                    t[k].cnt = 0;
                    break;
                }
    s->pkof = (int *)calloc((size_t)f->nreg + 1, sizeof(int));
    for (;;) {
        best = -1;
        for (k = 0; k < nt; k++)
            if (t[k].cnt > 0 && (best < 0 || t[k].cnt > t[best].cnt))
                best = k;
        if (best < 0)
            break;
        t[best].cnt = 0;
        for (k = 0; k < t[best].n && !s->pkof[t[best].r[k]]; k++)
            ;
        if (k < t[best].n)
            continue;
        s->o->pack = (struct px_pack *)realloc(s->o->pack, ((size_t)s->o->npack + 1) * sizeof *s->o->pack);
        s->o->pack[s->o->npack].n = t[best].n;
        s->o->pack[s->o->npack].g = newv(s, t[best].n == 4 ? PX_R_B128 : PX_R_B64);
        for (k = 0; k < t[best].n; k++) {
            s->o->pack[s->o->npack].v[k] = s->rb + t[best].r[k];
            s->pkof[t[best].r[k]] = s->o->npack + 1;
        }
        s->o->npack++;
    }
    free(t);
}

/* Whether a function has both 16-bit and fp8 matrix products (nwc's fp8 flash attention: S in bf16, P V / dV / dP in
   e4m3): zero_here's kernels. Elsewhere it moved bf16 convs both ways on an RTX 5060 Ti (ink3d's dconv 32x32 128^3
   -18.6% and +13.6%, M3's 16x16 256^3 +41%, winding's 32x32 192^3 +6 to +13%) and is not taken (PX_MMARZLALL: it is) */
static const struct px_func *mx_f;
static int mx_v;
static int mixmma(const struct px_func *f)
{
    int k, h = 0, q = 0;
    if (f == mx_f)
        return mx_v;
    for (k = 0; k < f->nst; k++)
        if (f->st[k].kind == PX_S_INSN && f->st[k].name && !strncmp(f->st[k].name, "mma.", 4)) {
            h |= strstr(f->st[k].name, ".bf16") || strstr(f->st[k].name, ".f16");
            q |= strstr(f->st[k].name, ".e4m3") || strstr(f->st[k].name, ".e5m2");
        }
    mx_f = f;
    return mx_v = h && q;
}

/* Whether register r's last write before statement st, in st's straight line (no label or branch between), is a mov of 0
   with no guard: an accumulator zeroed at each tile's start and accumulated into after (nwc's flash attention: 11 CS2R a
   key tile in the pv forward, each waited on by its first product, where ptxas has RZ). PX_NOMMARZL: not */
static int zero_here(const struct px_func *f, const struct px_stmt *st, int r)
{
    int i, j;
    if (getenv("PX_NOMMARZL") || (!mixmma(f) && !getenv("PX_MMARZLALL")))
        return 0;
    for (i = (int)(st - f->st) - 1; i >= 0; i--) {
        const struct px_stmt *q = &f->st[i];
        int defs = 0, nodef, hit = 0;
        if (q->kind == PX_S_LABEL || q->kind == PX_S_OPEN || q->kind == PX_S_CLOSE)
            return 0;
        if (q->kind != PX_S_INSN)
            continue;
        if (!strncmp(q->name, "bra", 3) || !strncmp(q->name, "ret", 3) || !strncmp(q->name, "call", 4) || !strncmp(q->name, "exit", 4))
            return 0;
        nodef = !strncmp(q->name, "st", 2) || !strncmp(q->name, "bar", 3) || !strncmp(q->name, "red", 3) || !strncmp(q->name, "cp.", 3) ||
                !strncmp(q->name, "prefetch", 8) || !strncmp(q->name, "trap", 4);
        if (nodef)
            continue;
        for (j = q->op0; j < q->op0 + q->nop && !hit; j++) {
            const struct px_opnd *x = &f->op[j];
            int isdef = j == q->op0 || defs > 0;
            if (x->kind == PX_O_VEC || x->kind == PX_O_LIST) {
                if (j == q->op0)
                    defs = x->n + 1;
            } else if (isdef && x->kind == PX_O_REG && (x->reg == r || x->reg2 == r))
                hit = 1;
            if (defs > 0)
                defs--;
        }
        if (hit)
            return !q->guard && q->nop == 2 &&
                   (!strcmp(q->name, "mov.f32") || !strcmp(q->name, "mov.b32") || !strcmp(q->name, "mov.u32") || !strcmp(q->name, "mov.s32")) &&
                   (f->op[q->op0 + 1].kind == PX_O_IMM || f->op[q->op0 + 1].kind == PX_O_FIMM) && f->op[q->op0 + 1].v == 0 && f->op[q->op0].reg2 < 0;
    }
    return 0;
}

/* The members of vector operand k (n of them: 2 or 4) in registers that follow each other; kind 3 on failure. */
/* Whether operand k of a statement is a vector of n zeros: constants, or registers that every write in the function
   sets to 0 (mov of 0 and nothing else). A matrix product's accumulator of zeros is then RZ, as ptxas has it: 96
   accumulators zeroed in front of the products of a winograd kernel (q44b6c1415ef18e5a), each a CS2R the product
   waited on, in a register that lived only for it. PX_NOMMARZ */
static const struct px_func *zr_f;
static unsigned char *zr_tab; /* of each register: 1 only zeros written, 2 something else, 0 not written */
static int zero_vec(struct is *s, const struct px_stmt *st, int k, int n)
{
    const struct px_func *f = s->f;
    const struct px_opnd *vec = arg(s, st, k);
    int i, j;
    if (getenv("PX_NOMMARZ") || !vec || vec->kind != PX_O_VEC || vec->n != n)
        return 0;
    if (zr_f != f) {
        zr_f = f;
        zr_tab = (unsigned char *)realloc(zr_tab, (size_t)f->nreg + 1);
        memset(zr_tab, 0, (size_t)f->nreg + 1);
        for (i = 0; i < f->nst; i++) {
            const struct px_stmt *q = &f->st[i];
            int defs = 0, nodef, zero;
            if (q->kind != PX_S_INSN)
                continue;
            nodef = !strncmp(q->name, "st", 2) || !strncmp(q->name, "br", 2) || !strncmp(q->name, "bar", 3) || !strncmp(q->name, "red", 3) ||
                    !strncmp(q->name, "cp.", 3) || !strncmp(q->name, "prefetch", 8) || !strncmp(q->name, "ret", 3) || !strncmp(q->name, "trap", 4);
            zero = !q->guard && q->nop == 2 && (!strcmp(q->name, "mov.f32") || !strcmp(q->name, "mov.b32") || !strcmp(q->name, "mov.u32") || !strcmp(q->name, "mov.s32")) &&
                   (f->op[q->op0 + 1].kind == PX_O_IMM || f->op[q->op0 + 1].kind == PX_O_FIMM) && f->op[q->op0 + 1].v == 0;
            for (j = q->op0; j < q->op0 + q->nop; j++) {
                const struct px_opnd *x = &f->op[j];
                int isdef = !nodef && (j == q->op0 || defs > 0);
                if (x->kind == PX_O_VEC || x->kind == PX_O_LIST) {
                    if (j == q->op0 && !nodef)
                        defs = x->n + 1;
                } else if (x->kind == PX_O_REG && x->reg >= 0 && x->reg < f->nreg) {
                    if (isdef)
                        zr_tab[x->reg] = (unsigned char)(zero && zr_tab[x->reg] != 2 ? 1 : 2);
                    if (x->reg2 >= 0 && x->reg2 < f->nreg)
                        zr_tab[x->reg2] = 2;
                }
                if (defs > 0)
                    defs--;
            }
        }
    }
    for (i = 1; i <= n; i++) {
        const struct px_opnd *x = &vec[i];
        if ((x->kind == PX_O_IMM || x->kind == PX_O_FIMM) && x->v == 0)
            continue;
        if (x->kind == PX_O_REG && !x->neg && x->reg2 < 0 && x->reg >= 0 && x->reg < f->nreg && (zr_tab[x->reg] == 1 || zero_here(f, st, x->reg)))
            continue;
        return 0;
    }
    return 1;
}

static struct val gather(struct is *s, const struct px_stmt *st, int k, int n)
{
    static const char *const in4[] = {"MOV ^0, $1", "MOV @0x, $1", "MOV @0y, $1", "MOV @0z, $1"};
    const struct px_opnd *vec = arg(s, st, k);
    struct val q, bad;
    int i;
    bad.kind = 3;
    bad.pack = 0;
    bad.v = 0;
    bad.imm = 0;
    if (!vec || vec->kind != PX_O_VEC || vec->n != n) {
        fail(s, "a vector of another length than the operation takes", st);
        return bad;
    }
    i = packof(s, vec);
    if (i >= 0) { /* (they follow each other already) */
        q = R(s->o->pack[i].v[0]);
        q.pack = i + 1;
        return q;
    }
    /* (two that are a half of a pack of four: read where they stand; the instruction counts as reading the
       pack) */
    if (n == 2 && s->pkof && vec[1].kind == PX_O_REG && vec[2].kind == PX_O_REG && vec[1].reg2 < 0 && vec[2].reg2 < 0 && !vec[1].neg && !vec[2].neg &&
        (i = s->pkof[vec[1].reg]) != 0 && s->pkof[vec[2].reg] == i && s->o->pack[i - 1].n == 4) {
        const struct px_pack *pp = &s->o->pack[i - 1];
        int h = pp->v[0] == s->rb + vec[1].reg && pp->v[1] == s->rb + vec[2].reg ? 0 : pp->v[2] == s->rb + vec[1].reg && pp->v[3] == s->rb + vec[2].reg ? 2 : -1;
        if (h >= 0) {
            q = R(pp->v[h]);
            q.pack = i;
            return q;
        }
    }
    q = R(newv(s, n == 4 ? PX_R_B128 : PX_R_B64));
    for (i = 0; i < n; i++) {
        struct val m;
        if (vec[i + 1].kind == PX_O_REG)
            m = R(s->rb + vec[i + 1].reg);
        else if (vec[i + 1].kind == PX_O_IMM || vec[i + 1].kind == PX_O_FIMM)
            m = I(vec[i + 1].v & 0xffffffffUL);
        else {
            fail(s, "a vector with a member that is neither a register nor a constant", st);
            return bad;
        }
        E(s, n == 4 ? in4[i] : i ? "MOV @0h, $1" : "MOV ^0, $1", 2, q, m);
    }
    return q;
}

/* the registers of q into the members of vector operand k */
static void scatter(struct is *s, const struct px_stmt *st, int k, struct val q)
{
    static const char *const out4[] = {"MOV @0, $1", "MOV @0, $1x", "MOV @0, $1y", "MOV @0, $1z"};
    const struct px_opnd *vec = arg(s, st, k);
    int i, pi = packof(s, vec);
    if (pi >= 0 && q.kind == 0 && !q.pack) {
        /* The vector is a pack: the instruction that wrote q (one of the last few, and nothing else names
           q) writes the pack itself. */
        const struct px_pack *pp = &s->o->pack[pi];
        int at = -1, refs = 0, j, x;
        for (j = s->o->ni - 1; j >= 0 && j >= s->o->ni - 4; j--)
            for (x = 0; x < s->o->i[j].nop; x++)
                if (s->o->i[j].op[x].v == q.v) {
                    refs++;
                    if (s->o->i[j].op[x].def && !s->o->i[j].op[x].half)
                        at = j;
                }
        if (at >= 0 && refs == 1 && s->o->i[at].nop + pp->n - 1 <= PX_MAXOPS && s->o->i[at].guard < 0) {
            struct px_minsn *mi = &s->o->i[at];
            for (x = 0; x < mi->nop; x++)
                if (mi->op[x].v == q.v)
                    mi->op[x].v = pp->v[0];
            for (j = 1; j < pp->n; j++) {
                mi->op[mi->nop].v = pp->v[j];
                mi->op[mi->nop].def = 1;
                mi->op[mi->nop].half = 0;
                mi->nop++;
            }
            return;
        }
    }
    for (i = 0; i < vec->n; i++)
        E(s, vec->n == 4 ? out4[i] : i ? "MOV @0, $1h" : "MOV @0, $1", 2, R(s->rb + vec[i + 1].reg), q);
}

/* A scale's selector, vector operand k: {byte, thread} as constants; byte + 4 * thread, or -1. */
static int scale_sel(struct is *s, const struct px_stmt *st, int k)
{
    const struct px_opnd *vec = arg(s, st, k);
    if (!vec || vec->kind != PX_O_VEC || vec->n != 2 || vec[1].kind != PX_O_IMM || vec[2].kind != PX_O_IMM || vec[2].v > 3 || vec[1].v > 3)
        return -1;
    return (int)(vec[1].v | vec[2].v << 2);
}

/* a / b and a % b of two unsigned 32-bit registers, b not 0, as ptxas computes them: 2^32 / b from the
   reciprocal of b as a float rounded up, made exact by one step, then the quotient corrected twice */
static void udiv32(struct is *s, struct val a, struct val b, struct val *q, struct val *r)
{
    /* (every step into a register of its own, and what comes of b alone first - 2^32 / b and -b: the same
       divisor again, or one that does not change in a loop, is then found by cl_gvn and cl_licm; the
       remainder is q * -b + a in one instruction. PX_DIVOLD: the steps as they were, in one register) */
    struct val f0 = R(newv(s, PX_R_B32)), f1 = R(newv(s, PX_R_B32)), f2 = R(newv(s, PX_R_B32)), q0 = R(newv(s, PX_R_B32));
    struct val nb = R(newv(s, PX_R_B32)), t = R(newv(s, PX_R_B32)), hi = R(newv(s, PX_R_B32)), rr = R(newv(s, PX_R_B32));
    struct val qq = R(newv(s, PX_R_B32)), rem = R(newv(s, PX_R_B32)), q1 = R(newv(s, PX_R_B32)), p = R(newv(s, PX_R_PRED));
    struct val qa = R(newv(s, PX_R_B32)), ra = R(newv(s, PX_R_B32)), p2 = R(newv(s, PX_R_PRED)), r1 = R(newv(s, PX_R_B32));
    struct val q2 = R(newv(s, PX_R_B32)), r2 = R(newv(s, PX_R_B32));
    *q = R(newv(s, PX_R_B32));
    *r = R(newv(s, PX_R_B32));
    if (getenv("PX_DIVOLD")) {
        E(s, "I2F.U32.RP @0, $1", 2, f0, b);
        E(s, "MUFU.RCP @0, $0", 1, f0);
        E(s, "IADD @0, $0, 0xffffffe", 1, f0);
        E(s, "F2I.FTZ.U32.TRUNC.NTZ @0, $1", 2, q0, f0);
        E(s, "IMAD @0, $1, $2, RZ", 3, t, q0, b);
        E(s, "IADD @0, RZ, -$0", 1, t);
        E(s, "IMAD.HI.U32 @0, $1, $0, RZ", 2, t, q0);
        E(s, "IADD @0, $1, $2", 3, rr, q0, t);
        E(s, "IMAD.HI.U32 @0, $1, $2, RZ", 3, qq, rr, a);
        E(s, "IMAD @0, $1, $2, RZ", 3, rem, qq, b);
        E(s, "IADD @0, $1, -$0", 2, rem, a);
        E(s, "ISETP.GE.U32.AND @0, PT, $1, $2, PT", 3, p, rem, b);
        E(s, "IADD @0, $1, 0x1", 2, q1, qq);
        E(s, "SEL @0, $1, $2, $3", 4, qa, q1, qq, p);
        E(s, "IADD @0, $1, -$2", 3, q1, rem, b);
        E(s, "SEL @0, $1, $2, $3", 4, ra, q1, rem, p);
        E(s, "ISETP.GE.U32.AND @0, PT, $1, $2, PT", 3, p2, ra, b);
        E(s, "IADD @0, $1, 0x1", 2, q1, qa);
        E(s, "SEL @0, $1, $2, $3", 4, *q, q1, qa, p2);
        E(s, "IADD @0, $1, -$2", 3, q1, ra, b);
        E(s, "SEL @0, $1, $2, $3", 4, *r, q1, ra, p2);
        return;
    }
    E(s, "I2F.U32.RP @0, $1", 2, f0, b);
    E(s, "MUFU.RCP @0, $1", 2, f1, f0);
    E(s, "IADD @0, $1, 0xffffffe", 2, f2, f1);
    E(s, "F2I.FTZ.U32.TRUNC.NTZ @0, $1", 2, q0, f2);
    E(s, "IADD @0, RZ, -$1", 2, nb, b);
    E(s, "IMAD @0, $1, $2, RZ", 3, t, q0, nb);
    E(s, "IMAD.HI.U32 @0, $1, $2, RZ", 3, hi, q0, t);
    E(s, "IADD @0, $1, $2", 3, rr, q0, hi);
    E(s, "IMAD.HI.U32 @0, $1, $2, RZ", 3, qq, rr, a);
    E(s, "IMAD @0, $1, $2, $3", 4, rem, qq, nb, a);
    E(s, "ISETP.GE.U32.AND @0, PT, $1, $2, PT", 3, p, rem, b);
    E(s, "IADD @0, $1, 0x1", 2, q1, qq);
    E(s, "SEL @0, $1, $2, $3", 4, qa, q1, qq, p);
    E(s, "IADD @0, $1, $2", 3, r1, rem, nb);
    E(s, "SEL @0, $1, $2, $3", 4, ra, r1, rem, p);
    E(s, "ISETP.GE.U32.AND @0, PT, $1, $2, PT", 3, p2, ra, b);
    E(s, "IADD @0, $1, 0x1", 2, q2, qa);
    E(s, "SEL @0, $1, $2, $3", 4, *q, q2, qa, p2);
    E(s, "IADD @0, $1, $2", 3, r2, ra, nb);
    E(s, "SEL @0, $1, $2, $3", 4, *r, r2, ra, p2);
}

/* d = the lower 64 bits of a * b (d is neither) */
static void mul64lo(struct is *s, struct val d, struct val a, struct val b)
{
    E(s, "IMAD.WIDE.U32 @0, $1, $2, RZ", 3, d, a, b);
    E(s, "IMAD @0h, $1h, $2, $0h", 3, d, a, b);
    E(s, "IMAD @0h, $1, $2h, $0h", 3, d, a, b);
}

/* d = the upper 64 bits of the unsigned a * b (d is neither) */
static void mulhi64(struct is *s, struct val d, struct val a, struct val b)
{
    struct val t = R(newv(s, PX_R_B64)), x = R(newv(s, PX_R_B64)), m1 = R(newv(s, PX_R_B64)), m2 = R(newv(s, PX_R_B64));
    E(s, "IMAD.WIDE.U32 @0, $1, $2, RZ", 3, t, a, b);
    E(s, "MOV ^0, $1h", 2, x, t);
    E(s, "MOV @0h, RZ", 1, x);
    E(s, "IMAD.WIDE.U32 @0, $1h, $2, $3", 4, m1, a, b, x);
    E(s, "MOV ^0, $1", 2, x, m1);
    E(s, "MOV @0h, RZ", 1, x);
    E(s, "IMAD.WIDE.U32 @0, $1, $2h, $3", 4, m2, a, b, x);
    E(s, "MOV ^0, $1h", 2, x, m1);
    E(s, "MOV @0h, RZ", 1, x);
    E(s, "IMAD.WIDE.U32 @0, $1h, $2h, $3", 4, d, a, b, x);
    E(s, "MOV ^0, $1h", 2, x, m2);
    E(s, "MOV @0h, RZ", 1, x);
    E(s, "IADD.64 @0, $0, $1", 2, d, x);
}

/* Products that become part of the sums that use them. ptxas makes one instruction (FFMA, DFMA) of a mul and an
 * add or sub of its result when neither names a rounding mode and both flush alike, if every use of the
 * product is such a sum (the product itself then goes); of two products added, the first operand's. The
 * results differ from a rounded product's in the last bit, so the same is done here. Only where it is plain
 * that the values are the same: the product and what it multiplies are registers written once in the
 * function, none of it under a guard. (ptxas also follows values through registers written more than once;
 * there the two compilers can still differ.) PX_NOFUSE: no fusion. */
static const char *fuse_kind(const char *name, int *sub)
{
    static const char *const k[][4] = {{"mul.f32", "add.f32", "sub.f32", "f32"}, {"mul.ftz.f32", "add.ftz.f32", "sub.ftz.f32", "ftz"},
                                       {"mul.f64", "add.f64", "sub.f64", "f64"}};
    int i;
    for (i = 0; i < 3; i++) {
        if (!strcmp(name, k[i][0])) {
            *sub = -1;
            return k[i][3];
        }
        if (!strcmp(name, k[i][1]) || !strcmp(name, k[i][2])) {
            *sub = !strcmp(name, k[i][2]);
            return k[i][3];
        }
    }
    return 0;
}

/* what a statement does with a register: 1 writes it, 2 reads it */
static int st_occ(const struct px_func *f, const struct px_stmt *st, int reg)
{
    int j, defs = 0, r = 0, nodef;
    if (st->kind != PX_S_INSN)
        return 0;
    nodef = !strncmp(st->name, "st", 2) || !strncmp(st->name, "br", 2) || !strncmp(st->name, "bar", 3) || !strncmp(st->name, "red", 3) ||
            !strncmp(st->name, "cp.", 3) || !strncmp(st->name, "prefetch", 8) || !strncmp(st->name, "ret", 3) || !strncmp(st->name, "trap", 4);
    if (st->guard && st->greg == reg)
        r |= 2;
    /* (the first operand is what is written: a register, or the members of a vector or a list) */
    for (j = st->op0; j < st->op0 + st->nop; j++) {
        const struct px_opnd *q = &f->op[j];
        int isdef = !nodef && (j == st->op0 || defs > 0);
        if (q->kind == PX_O_VEC || q->kind == PX_O_LIST) {
            if (j == st->op0 && !nodef)
                defs = q->n + 1;
        } else if (q->kind == PX_O_REG) {
            if (q->reg == reg)
                r |= isdef ? 1 : 2;
            if (q->reg2 == reg)
                r |= 1;
        } else if (q->kind == PX_O_MEM && q->reg == reg)
            r |= 2;
        if (defs > 0)
            defs--;
    }
    return r;
}

static int fuse_edge(const struct px_stmt *st)
{
    return st->kind == PX_S_LABEL || (st->kind == PX_S_INSN && (!strncmp(st->name, "br", 2) || !strncmp(st->name, "call", 4)));
}

/* the statement whose value register reg holds at statement a: the nearest one before it in its straight
   line that writes it, else the only one of the function that does; -1: not known */
/* Whether operand k of a statement is a register that holds a 32-bit value extended to 64 bits wherever it is
   written: 1 with its sign (each write is cvt.s64.s32), 2 with zeros (cvt.u64.u32), 0 neither. */
static const struct px_func *sx_f;
static unsigned char *sx_tab;
static int sx_kind(struct is *s, const struct px_stmt *st, int k)
{
    const struct px_func *f = s->f;
    const struct px_opnd *a = arg(s, st, k);
    int i, j;
    if (getenv("PX_NOSXMUL") || !a || a->kind != PX_O_REG || a->reg < 0 || a->reg >= f->nreg)
        return 0;
    if (sx_f != f) {
        sx_f = f;
        sx_tab = (unsigned char *)realloc(sx_tab, (size_t)f->nreg + 1);
        memset(sx_tab, 0, (size_t)f->nreg + 1);
        for (i = 0; i < f->nst; i++) {
            const struct px_stmt *q = &f->st[i];
            int defs = 0, nodef, kind;
            if (q->kind != PX_S_INSN)
                continue;
            nodef = !strncmp(q->name, "st", 2) || !strncmp(q->name, "br", 2) || !strncmp(q->name, "bar", 3) || !strncmp(q->name, "red", 3) ||
                    !strncmp(q->name, "cp.", 3) || !strncmp(q->name, "prefetch", 8) || !strncmp(q->name, "ret", 3) || !strncmp(q->name, "trap", 4);
            kind = !strcmp(q->name, "cvt.s64.s32") ? 1 : !strcmp(q->name, "cvt.u64.u32") ? 2 : 3;
            for (j = q->op0; j < q->op0 + q->nop; j++) {
                const struct px_opnd *x = &f->op[j];
                int isdef = !nodef && (j == q->op0 || defs > 0);
                if (x->kind == PX_O_VEC || x->kind == PX_O_LIST) {
                    if (j == q->op0 && !nodef)
                        defs = x->n + 1;
                } else if (x->kind == PX_O_REG && x->reg >= 0 && x->reg < f->nreg) {
                    if (isdef)
                        sx_tab[x->reg] = (unsigned char)(!sx_tab[x->reg] || sx_tab[x->reg] == kind ? kind : 3);
                    if (x->reg2 >= 0 && x->reg2 < f->nreg)
                        sx_tab[x->reg2] = 3;
                }
                if (defs > 0)
                    defs--;
            }
        }
    }
    return sx_tab[a->reg] == 1 ? 1 : sx_tab[a->reg] == 2 ? 2 : 0;
}

/* The statement that writes register reg last before statement st, in the same straight line - no label
   between, no guard on it, the register its first operand alone; 0 if there is none such. */
static const struct px_stmt *line_def(const struct px_func *f, const struct px_stmt *st, int reg)
{
    const struct px_stmt *q;
    int j, n = 0;
    for (q = st - 1; q >= f->st && n < 48; q--, n++) {
        if (q->kind != PX_S_INSN)
            return 0;
        for (j = q->op0; j < q->op0 + q->nop; j++) {
            const struct px_opnd *x = &f->op[j];
            if (x->kind == PX_O_VEC || x->kind == PX_O_LIST)
                return 0;
            if (x->kind == PX_O_REG && (x->reg == reg || x->reg2 == reg) && j == q->op0)
                return q->guard || x->reg2 >= 0 || !strncmp(q->name, "st", 2) ? 0 : q;
        }
    }
    return 0;
}
/* operand k of st is the f32 1.0: written out, or a register a "mov.f32 r, 0f3F800000" wrote, unguarded */
static int f32_one(struct is *s, const struct px_stmt *st, int k)
{
    const struct px_opnd *a = arg(s, st, k), *q0;
    const struct px_stmt *d;
    if (!a)
        return 0;
    if (a->kind == PX_O_FIMM)
        return a->w == 4 && (unsigned)a->v == 0x3f800000u;
    if (a->kind != PX_O_REG || a->reg2 >= 0 || !(d = line_def(s->f, st, a->reg)) || d->guard || strcmp(d->name, "mov.f32") || d->nop != 2)
        return 0;
    q0 = &s->f->op[d->op0];
    return q0[1].kind == PX_O_FIMM && q0[1].w == 4 && (unsigned)q0[1].v == 0x3f800000u;
}

/* How often a register stands in the function's statements, written or read or as a guard. */
static const struct px_func *ru_f;
static int *ru_tab;

/* The tables above are of one function, known by its address: a function of the next module (or the next text) can
   stand where the last one stood, and the tables would be that one's. Forgotten at each function's start (px_isel,
   px_compile). zero_vec's stale table made 12 of the 48 HMMAs of an attention forward kernel (qe1ff1bdfa8bd76ef)
   add to RZ where their accumulators were not zeros, in a process that had compiled other kernels before it (nwc's
   precompile children; pxtool alone was right): winding --ref pts_r2 rel 1.6e-1 to 2.8e-1, by the plan. */
void px_isel_forget(void)
{
    rc_f = 0;
    zr_f = 0;
    sx_f = 0;
    ru_f = 0;
    ff_f = 0;
    mx_f = 0; /* (mixmma's: a function freed and another made at its address took its answer - M3's fp8 attention
                 backward lost the zeroed-accumulator rule after some other kernels, 24.4 ms against 21.3) */
    px_ra_forget();
}
static int reg_occ(const struct px_func *f, int reg)
{
    int i;
    if (ru_f != f) {
        ru_f = f;
        ru_tab = (int *)realloc(ru_tab, ((size_t)f->nreg + 1) * sizeof(int));
        memset(ru_tab, 0, ((size_t)f->nreg + 1) * sizeof(int));
        for (i = 0; i < f->nop; i++) {
            const struct px_opnd *x = &f->op[i];
            if ((x->kind == PX_O_REG || x->kind == PX_O_MEM) && x->reg >= 0 && x->reg < f->nreg)
                ru_tab[x->reg]++;
            if (x->kind == PX_O_REG && x->reg2 >= 0 && x->reg2 < f->nreg)
                ru_tab[x->reg2]++;
        }
        for (i = 0; i < f->nst; i++)
            if (f->st[i].guard && f->st[i].greg >= 0 && f->st[i].greg < f->nreg)
                ru_tab[f->st[i].greg]++;
    }
    return reg >= 0 && reg < f->nreg ? ru_tab[reg] : 99;
}

/* "add.s64 d, a, x" (x operand side of st) whose x is "shl.b64 x, c, k" in the same straight line, k 1 to 31,
   read by this sum alone, c still what the shift read: the shift's statement, else 0. */
static const struct px_stmt *lea64_shift(struct is *s, const struct px_stmt *st, int side)
{
    const struct px_opnd *x, *y, *c, *kk;
    const struct px_stmt *d;
    if (px_isel_safe || !getenv("PX_LEA64") || st->kind != PX_S_INSN || st->nop != 3 || st->guard || (strcmp(st->name, "add.s64") && strcmp(st->name, "add.u64")))
        return 0;
    x = &s->f->op[st->op0 + side], y = &s->f->op[st->op0 + 3 - side];
    if (x->kind != PX_O_REG || y->kind != PX_O_REG || x->reg == y->reg || x->reg2 >= 0 || y->reg2 >= 0 || reg_occ(s->f, x->reg) != 2)
        return 0;
    d = line_def(s->f, st, x->reg);
    if (!d || strcmp(d->name, "shl.b64") || d->nop != 3)
        return 0;
    c = &s->f->op[d->op0 + 1], kk = &s->f->op[d->op0 + 2];
    if (c->kind != PX_O_REG || c->reg == x->reg || kk->kind != PX_O_IMM || kk->v < 1 || kk->v > 31)
        return 0;
    if (line_def(s->f, st, c->reg) != line_def(s->f, d, c->reg))
        return 0;
    return d;
}

/* Operand k of st, a register that "neg.f32 n, x" without a guard wrote in the same straight line, x not
   written since: that statement (the operand is then -x, the negation an operand's modifier), else 0.
   PX_NONEGF: never */
static const struct px_stmt *neg_src(struct is *s, const struct px_stmt *st, int k)
{
    const struct px_opnd *a = &s->f->op[st->op0 + k], *x;
    const struct px_stmt *d;
    if (px_isel_safe || getenv("PX_NONEGF") || a->kind != PX_O_REG || a->reg2 >= 0 || !(d = line_def(s->f, st, a->reg)) ||
        d->guard || strcmp(d->name, "neg.f32") || d->nop != 2)
        return 0;
    x = &s->f->op[d->op0 + 1];
    if (x->kind != PX_O_REG || x->reg2 >= 0 || x->reg == a->reg || line_def(s->f, st, x->reg) != line_def(s->f, d, x->reg))
        return 0;
    return d;
}

/* Whether the register that is operand k of st is, there, at least the smallest normal number or not a number
   at all: "add.f32 d, c, e" in the same straight line, c a number written out that is so (as it stands or
   by a mov.f32), e the result of ex2.approx (nothing below zero comes from that). PX_NODIVRNG: never. */
static int f_normal(struct is *s, const struct px_stmt *st, int k)
{
    const struct px_func *f = s->f;
    const struct px_opnd *a = arg(s, st, k);
    const struct px_stmt *d, *q;
    int i, big = 0, pos = 0;
    if (getenv("PX_NODIVRNG") || !a || a->kind != PX_O_REG)
        return 0;
    d = line_def(f, st, a->reg);
    if (!d || d->nop != 3 || (strcmp(d->name, "add.f32") && strcmp(d->name, "add.ftz.f32")))
        return 0;
    for (i = 1; i < 3; i++) {
        const struct px_opnd *x = &f->op[d->op0 + i];
        if (x->kind == PX_O_REG && (q = line_def(f, d, x->reg)) != 0) {
            if (!strcmp(q->name, "mov.f32") && q->nop == 2)
                x = &f->op[q->op0 + 1];
            else if (!strncmp(q->name, "ex2.approx", 10))
                pos++;
        }
        /* (a number of 32 bits, above zero and normal; not infinite - that and minus infinity are no number) */
        if (x->kind == PX_O_FIMM && x->w == 4 && (x->v & 0xffffffffUL) >= 0x00800000UL && (x->v & 0xffffffffUL) < 0x7f800000UL)
            big++;
    }
    return big == 1 && pos == 1;
}

static int fuse_reach(const struct px_func *f, int a, int reg, const int *ndef, const int *defst)
{
    int k;
    for (k = a - 1; k >= 0 && !fuse_edge(&f->st[k]); k--)
        if (st_occ(f, &f->st[k], reg) & 1)
            return f->st[k].guard ? -1 : k;
    return ndef[reg] == 1 ? defst[reg] : -1;
}

/* are the registers product m multiplies still what they were at statement a? */
static int fuse_srcok(const struct px_func *f, int m, int a, const int *ndef)
{
    const struct px_opnd *q = &f->op[f->st[m].op0];
    int j, k;
    for (j = 1; j < 3; j++) {
        if (q[j].kind != PX_O_REG || ndef[q[j].reg] == 1)
            continue;
        if (m >= a)
            return 0;
        for (k = m + 1; k < a; k++)
            if (fuse_edge(&f->st[k]) || (st_occ(f, &f->st[k], q[j].reg) & 1))
                return 0;
    }
    return 1;
}

/* operand k of statement st: a register that a cvt.s64.s32 earlier in the same straight line wrote, from a 32-bit
   register not written since: that register (its PTX number), else -1 (sx_src) */
static int xx_src(struct is *s, const struct px_stmt *st, int k, const char *cv);
static int sx_src(struct is *s, const struct px_stmt *st, int k)
{
    return xx_src(s, st, k, "cvt.s64.s32");
}

/* the same for a cvt.u64.u32: the upper half nothing (PX_NOZXSRC) */
static int zx_src(struct is *s, const struct px_stmt *st, int k)
{
    if (getenv("PX_NOZXSRC"))
        return -1;
    return xx_src(s, st, k, "cvt.u64.u32");
}

static int xx_src(struct is *s, const struct px_stmt *st, int k, const char *cv)
{
    const struct px_func *f = s->f;
    const struct px_opnd *a = arg(s, st, k);
    int i = (int)(st - f->st), j, x;
    if (getenv("PX_NOSXSRC") || !a || a->kind != PX_O_REG || a->reg < 0 || a->reg >= f->nreg || a->reg2 >= 0)
        return -1;
    for (j = i - 1; j >= 0 && !fuse_edge(&f->st[j]); j--)
        if (st_occ(f, &f->st[j], a->reg) & 1)
            break;
    if (j < 0 || fuse_edge(&f->st[j]) || f->st[j].guard || strcmp(f->st[j].name, cv) || f->st[j].nop != 2)
        return -1;
    if (f->op[f->st[j].op0 + 1].kind != PX_O_REG || f->op[f->st[j].op0 + 1].reg2 >= 0)
        return -1;
    x = f->op[f->st[j].op0 + 1].reg;
    for (j = j + 1; j < i; j++)
        if (st_occ(f, &f->st[j], x) & 1)
            return -1;
    return x;
}

/* "mul.lo.s64 t, x, C; shl.b64 d, t, k" where t is read by the shift alone is "mul.lo.s64 d, x, C << k": a product by a
   number is two instructions (IMAD.WIDE.U32 and IMAD for the upper half) and a 64-bit shift two more (SHF.L.U32,
   SHF.L.U64.HI) - mcc's row * width * sizeof of nwc's conv tiles, 23 of them in a winograd kernel (q44b6c1415ef18e5a),
   where ptxas has none. The product's statement selects nothing, the shift's the product. Where t is written once and
   read once, the product in the same straight line before the shift, x not written between, C << k below 2^31.
   PX_NOMSHL */
static int *mshl_plan(const struct px_func *f)
{
    int *pl, *ndef, *nuse, *defst, i, j, n = 0;
    if (getenv("PX_NOMSHL") || !f->nreg)
        return 0;
    pl = (int *)calloc((size_t)f->nst + 1, sizeof(int));
    ndef = (int *)calloc((size_t)f->nreg * 3 + 3, sizeof(int));
    nuse = ndef + f->nreg + 1, defst = nuse + f->nreg + 1;
    for (i = 0; i < f->nst; i++) {
        const struct px_stmt *st = &f->st[i];
        int defs = 0, nodef;
        if (st->kind != PX_S_INSN)
            continue;
        nodef = !strncmp(st->name, "st", 2) || !strncmp(st->name, "br", 2) || !strncmp(st->name, "bar", 3) || !strncmp(st->name, "red", 3) ||
                !strncmp(st->name, "cp.", 3) || !strncmp(st->name, "prefetch", 8) || !strncmp(st->name, "ret", 3) || !strncmp(st->name, "trap", 4);
        if (st->guard && st->greg >= 0 && st->greg < f->nreg)
            nuse[st->greg]++;
        for (j = st->op0; j < st->op0 + st->nop; j++) {
            const struct px_opnd *q = &f->op[j];
            int isdef = !nodef && (j == st->op0 || defs > 0);
            if (q->kind == PX_O_VEC || q->kind == PX_O_LIST) {
                if (j == st->op0 && !nodef)
                    defs = q->n + 1;
            } else if (q->kind == PX_O_REG && q->reg >= 0 && q->reg < f->nreg) {
                if (isdef)
                    ndef[q->reg]++, defst[q->reg] = i;
                else
                    nuse[q->reg]++;
                if (q->reg2 >= 0 && q->reg2 < f->nreg)
                    ndef[q->reg2] += 2;
            } else if (q->kind == PX_O_MEM && q->reg >= 0 && q->reg < f->nreg)
                nuse[q->reg]++;
            if (defs > 0)
                defs--;
        }
    }
    for (i = 0; i < f->nst; i++) {
        const struct px_stmt *st = &f->st[i], *m;
        const struct px_opnd *q = &f->op[st->op0], *mq;
        int t, x, k, ok = 1;
        if (st->kind != PX_S_INSN || st->guard || st->nop != 3 || strcmp(st->name, "shl.b64") || q[0].kind != PX_O_REG || q[0].reg2 >= 0 ||
            q[1].kind != PX_O_REG || q[2].kind != PX_O_IMM || q[2].v > 31)
            continue;
        t = q[1].reg;
        if (t < 0 || t >= f->nreg || ndef[t] != 1 || nuse[t] != 1 || defst[t] >= i)
            continue;
        m = &f->st[defst[t]], mq = &f->op[m->op0];
        if (m->kind != PX_S_INSN || m->guard || m->nop != 3 || (strcmp(m->name, "mul.lo.s64") && strcmp(m->name, "mul.lo.u64")) || mq[0].reg2 >= 0 ||
            mq[1].kind != PX_O_REG || mq[2].kind != PX_O_IMM || mq[2].v >= 0x7fffffffUL || (mq[2].v << q[2].v) >= 0x7fffffffUL)
            continue;
        x = mq[1].reg;
        if (x == t || x == q[0].reg)
            continue;
        for (k = defst[t] + 1; k < i && ok; k++)
            if (fuse_edge(&f->st[k]) || (st_occ(f, &f->st[k], x) & 1))
                ok = 0;
        if (!ok)
            continue;
        pl[defst[t]] = -1;
        pl[i] = defst[t] + 1;
        n++;
    }
    free(ndef);
    if (!n) {
        free(pl);
        return 0;
    }
    return pl;
}

static int *fusion(const struct px_func *f)
{
    int *fz, *ndef, *nuse, *defst, *valid, *need, *nf, i, j, again;
    if (getenv("PX_NOFUSE") || !f->nreg)
        return 0;
    fz = (int *)calloc((size_t)f->nst + 1, sizeof(int));
    ndef = (int *)calloc((size_t)f->nreg * 3 + (size_t)f->nst * 3 + 8, sizeof(int));
    nuse = ndef + f->nreg, defst = nuse + f->nreg, valid = defst + f->nreg, need = valid + f->nst, nf = need + f->nst;
    for (i = 0; i < f->nst; i++) {
        const struct px_stmt *st = &f->st[i];
        int defs = 0, nodef;
        if (st->kind != PX_S_INSN)
            continue;
        nodef = !strncmp(st->name, "st", 2) || !strncmp(st->name, "br", 2) || !strncmp(st->name, "bar", 3) || !strncmp(st->name, "red", 3) ||
                !strncmp(st->name, "cp.", 3) || !strncmp(st->name, "prefetch", 8) || !strncmp(st->name, "ret", 3) || !strncmp(st->name, "trap", 4);
        if (st->guard && st->greg >= 0 && st->greg < f->nreg)
            nuse[st->greg]++;
        for (j = st->op0; j < st->op0 + st->nop; j++) {
            const struct px_opnd *q = &f->op[j];
            int isdef = !nodef && (j == st->op0 || defs > 0);
            if (q->kind == PX_O_VEC || q->kind == PX_O_LIST) {
                if (j == st->op0 && !nodef)
                    defs = q->n + 1;
            } else if (q->kind == PX_O_REG && q->reg >= 0 && q->reg < f->nreg) {
                if (isdef) {
                    ndef[q->reg]++;
                    defst[q->reg] = i;
                } else
                    nuse[q->reg]++;
                if (q->reg2 >= 0 && q->reg2 < f->nreg)
                    ndef[q->reg2] += 2; /* (a pair: left alone) */
            } else if (q->kind == PX_O_MEM && q->reg >= 0 && q->reg < f->nreg)
                nuse[q->reg]++;
            if (defs > 0)
                defs--;
        }
    }
    /* the products that may go, and how many uses each has */
    for (i = 0; i < f->nst; i++) {
        const struct px_stmt *st = &f->st[i];
        const struct px_opnd *q = &f->op[st->op0];
        int sub, d, k, n = 0, ended = 0;
        if (st->kind != PX_S_INSN || st->guard || st->nop != 3 || !fuse_kind(st->name, &sub) || sub >= 0)
            continue;
        if (q[0].kind != PX_O_REG || q[0].reg2 >= 0)
            continue;
        d = q[0].reg;
        for (j = 1; j < 3; j++)
            if (!(q[j].kind == PX_O_FIMM || (q[j].kind == PX_O_REG && q[j].reg != d)))
                break;
        if (j < 3)
            continue;
        if (ndef[d] == 1) {
            valid[i] = 1;
            need[i] = nuse[d];
            continue;
        }
        /* written elsewhere too: its uses are those up to the next write, which must come in the same straight line */
        for (k = i + 1; k < f->nst && !fuse_edge(&f->st[k]) && !ended; k++) {
            int oc = st_occ(f, &f->st[k], d);
            if (oc & 2)
                n++;
            if (oc & 1) {
                if (f->st[k].guard)
                    break;
                ended = 1;
            }
        }
        if (ended) {
            valid[i] = 1;
            need[i] = n;
        }
    }
    do {
        again = 0;
        for (i = 0; i < f->nst; i++)
            fz[i] = nf[i] = 0;
        for (i = 0; i < f->nst; i++) {
            const struct px_stmt *st = &f->st[i];
            const struct px_opnd *q = &f->op[st->op0];
            const char *k, *km;
            int sub, msub, m[2], x;
            if (st->kind != PX_S_INSN || st->guard || st->nop != 3 || !(k = fuse_kind(st->name, &sub)) || sub < 0 || q[0].kind != PX_O_REG)
                continue;
            for (x = 0; x < 2; x++) {
                m[x] = q[x + 1].kind == PX_O_REG ? fuse_reach(f, i, q[x + 1].reg, ndef, defst) : -1;
                if (m[x] >= 0 && !(valid[m[x]] && (km = fuse_kind(f->st[m[x]].name, &msub)) && !strcmp(k, km) && fuse_srcok(f, m[x], i, ndef)))
                    m[x] = -1;
            }
            if (m[0] >= 0 && m[0] == m[1])
                continue; /* (a product added to itself: not fused) */
            if (m[0] < 0 && m[1] < 0)
                continue;
            x = m[0] >= 0 ? m[0] : m[1];
            fz[i] = x + 1;
            nf[x]++;
        }
        /* a product with another use stays, and nothing takes it */
        for (i = 0; i < f->nst; i++)
            if (valid[i] && nf[i] != need[i]) {
                valid[i] = 0;
                again = 1;
            }
    } while (again);
    for (i = 0; i < f->nst; i++)
        if (valid[i] && nf[i] > 0)
            fz[i] = -1;
    free(ndef);
    return fz;
}

/* ---- sm_100 / sm_103: the tensor memory and its matrix products (tcgen05), as ptxas writes them for sm_103a
 * (docs/sass-sm103.md, section 4). What one thread issues for the warp (mma, commit, cp) goes through a loop
 * over the threads that reach it, ELECT choosing one each time, its operands broadcast into uniform registers
 * (R2UR.BROADCAST): the loop runs once where one thread issues, as in nwc's kernels. Their uniform registers
 * are UR64 .. UR73, which nothing else here names (px_ra's go up to UR62, px_selur's down from it, UR79 a warp
 * reduction's); the instruction holds scoreboard counter 1 until it has read them, and nothing writes them
 * again before. ---- */

/* operand k, an address [r] or [r+c], into a register (c added) */
static struct val t5_addr(struct is *s, const struct px_stmt *st, int k)
{
    const struct px_opnd *a = arg(s, st, k);
    struct val r;
    if (!a || a->kind != PX_O_MEM || a->reg < 0) {
        fail(s, "tcgen05: an address that is not a register", st);
        return I(0);
    }
    if (!a->off)
        return R(s->rb + a->reg);
    r = R(newv(s, PX_R_B32));
    E(s, "IADD @0, $1, $2", 3, r, R(s->rb + a->reg), I((px_u64)a->off & 0xffffffffUL));
    return r;
}

/* the loop's head: p0 (true in every thread that is here), its label; *p1 the elected thread */
static int t5_loop(struct is *s, struct val *p0, struct val *p1)
{
    int l = s->o->nlab++;
    struct px_minsn *mi;
    *p0 = R(newv(s, PX_R_PRED));
    *p1 = R(newv(s, PX_R_PRED));
    E(s, "PLOP3.LUT @0, PT, PT, PT, PT, 0x80, 0x8", 1, *p0);
    /* (p1 written before the loop too: the guarded ELECT alone would keep it alive from the kernel's start) */
    E(s, "PLOP3.LUT @0, PT, PT, PT, PT, 0x8, 0x80", 1, *p1);
    mi = newi(s), mi->label = l;
    mi = E(s, "ELECT @0, URZ, PT", 1, *p1);
    mi->guard = p0->v;
    return l;
}

/* a broadcast into uniform register u from the elected thread */
static void t5_bc(struct is *s, struct val p1, int u, const char *part, struct val v)
{
    char f[64];
    struct px_minsn *mi;
    sprintf(f, "R2UR.BROADCAST UR%d, $0%s", u, part);
    mi = E(s, f, 1, v);
    mi->guard = p1.v;
}

/* the loop's end: the elected thread is done; the instruction (text, counter 1 held until it has read its
   uniform registers) and the branch back while a thread is left */
static void t5_end(struct is *s, struct val p0, struct val p1, int l, const char *insn)
{
    struct px_minsn *mi;
    char f[200];
    mi = E(s, "PLOP3.LUT @0, PT, $1, PT, PT, 0x8, 0x80", 2, p0, p1);
    mi->guard = p1.v;
    E(s, "PLOP3.LUT @0, PT, PT, PT, PT, 0x8, 0x80", 1, p1);
    sprintf(f, "%s %%r1", insn);
    E(s, f, 0);
    E(s, "NOP %b1", 0);
    mi = E(s, "BRA.U.ANY", 0), mi->target = l, mi->guard = p0.v;
}

static int sel_tc5(struct is *s, const struct px_stmt *st, int na)
{
    const char *n = st->name;
    struct px_minsn *mi;
    struct val p0, p1;
    int l;
    if (strncmp(n, "tcgen05.", 8) && strncmp(n, "cp.async.bulk.", 14) && strcmp(n, "fence.proxy.async.shared::cta") &&
        strcmp(n, "mbarrier.arrive.shared::cta.b64") && strcmp(n, "mbarrier.expect_tx.shared::cta.b64"))
        return 0;
    /* (sm_10x only: elsewhere what was selected before stays as it was) */
    if (!SASS_SM10X)
        return 0;
    if (st->guard) {
        fail(s, "tcgen05 under a guard: not selected yet", st);
        return 1;
    }
    if (!strcmp(n, "tcgen05.fence::before_thread_sync") || !strcmp(n, "tcgen05.fence::after_thread_sync") ||
        !strcmp(n, "tcgen05.wait::ld.sync.aligned") || !strcmp(n, "tcgen05.wait::st.sync.aligned"))
        return 1; /* (nothing of their own: ptxas has none; the loads below are waited for where they are) */
    if (!strcmp(n, "fence.proxy.async.shared::cta") && na == 0) {
        E(s, "MEMBAR.ALL.CTA %r1", 0);
        E(s, "FENCE.VIEW.ASYNC.S %b1 %w1", 0);
        E(s, "NOP %b1", 0);
        return 1;
    }
    if (!strcmp(n, "mbarrier.arrive.shared::cta.b64") && na == 2) {
        /* (the state it returns is not kept: "_") */
        E(s, "SYNCS.ARRIVE.TRANS64.A1T0 RZ, [$0+URZ], RZ %r1", 1, t5_addr(s, st, 1));
        E(s, "NOP %b1", 0);
        return 1;
    }
    if (!strcmp(n, "tcgen05.alloc.cta_group::1.sync.aligned.shared::cta.b32") && na == 2) {
        /* one thread of the warp: the columns / 32 in UR64, a place for them found (and waited for: NANOSLEEP)
           into UR65, its column written to the shared word */
        struct val pe = R(newv(s, PX_R_PRED)), nc = R(newv(s, PX_R_B32)), c = R(newv(s, PX_R_B32)), ad = t5_addr(s, st, 0);
        int again = s->o->nlab++, done = s->o->nlab++, skip = s->o->nlab++;
        E(s, "ELECT @0, URZ, PT", 1, pe);
        mi = E(s, "BRA", 0), mi->target = skip, mi->guard = pe.v, mi->gneg = 1;
        if (isimm(s, st, 1))
            E(s, "MOV @0, $1", 2, nc, I(V(s, st, 1).imm >> 5));
        else
            E(s, "SHF.R.U32.HI @0, RZ, 0x5, $1", 2, nc, V(s, st, 1));
        E(s, "R2UR UR64, $0", 1, nc);
        mi = newi(s), mi->label = again;
        E(s, "DEPBAR.LE SB0, 0x36", 0);
        E(s, "UTCATOMSWS.FIND_AND_SET.ALIGN UP0, UR65, UR64 %w1", 0);
        E(s, "NOP %b1", 0);
        mi = E(s, "BRA.U UP0,", 0), mi->target = done, mi->fall = 1;
        E(s, "NANOSLEEP 0x64", 0);
        mi = E(s, "BRA", 0), mi->target = again;
        mi = newi(s), mi->label = done;
        E(s, "MOV @0, UR65", 1, c);
        E(s, "SHF.L.U32 @0, $0, 0x5, RZ", 1, c);
        E(s, "STS [$0], $1", 2, ad, c);
        mi = newi(s), mi->label = skip;
        E(s, "WARPSYNC.ALL", 0);
        return 1;
    }
    if (!strcmp(n, "tcgen05.relinquish_alloc_permit.cta_group::1.sync.aligned") && na == 0) {
        E(s, "UVIRTCOUNT.DEALLOC.SMPOOL 0x80", 0);
        return 1;
    }
    if (!strcmp(n, "tcgen05.dealloc.cta_group::1.sync.aligned.b32") && na == 2) {
        /* the columns' bits ((1 << columns / 32) - 1 at column / 32) cleared, from one thread */
        struct val pe = R(newv(s, PX_R_PRED)), nc = R(newv(s, PX_R_B32)), m = R(newv(s, PX_R_B32)), col = R(newv(s, PX_R_B32));
        if (isimm(s, st, 1))
            E(s, "MOV @0, $1", 2, nc, I(V(s, st, 1).imm >> 5));
        else
            E(s, "SHF.R.U32.HI @0, RZ, 0x5, $1", 2, nc, V(s, st, 1));
        E(s, "MOV @0, 0xffffffff", 1, m);
        E(s, "SHF.L.U32 @0, $0, $1, RZ", 2, m, nc);
        E(s, "LOP3.LUT @0, RZ, $0, RZ, 0x33, !PT", 1, m);
        E(s, "LOP3.LUT @0, $1, 0xffff, RZ, 0xc0, !PT", 2, col, VR(s, st, 0, PX_R_B32));
        E(s, "SHF.R.U32.HI @0, RZ, 0x5, $0", 1, col);
        E(s, "SHF.L.U32 @0, $0, $1, RZ", 2, m, col);
        E(s, "LOP3.LUT @0, RZ, $0, RZ, 0x33, !PT", 1, m);
        E(s, "WARPSYNC.ALL", 0);
        E(s, "ELECT @0, URZ, PT", 1, pe);
        mi = E(s, "R2UR.BROADCAST UR64, $0", 1, m);
        mi->guard = pe.v;
        E(s, "UTCATOMSWS.AND URZ, UR64 %r1", 0);
        E(s, "NOP %b1", 0);
        return 1;
    }
    if (!strncmp(n, "tcgen05.mma.cta_group::1.kind::", 31) && (na == 5 || na == 7)) {
        /* [d], a's descriptor, b's, the instruction's, ([a's scales], [b's scales],) whether d is added to */
        const char *k = n + 31, *mn = 0;
        struct val pen;
        int mx = na == 7;
        if (!mx && !strcmp(k, "f16"))
            mn = "UTCHMMA";
        else if (!mx && !strcmp(k, "f8f6f4"))
            mn = "UTCQMMA";
        else if (mx && !strcmp(k, "mxf4nvf4.block_scale.scale_vec::4X"))
            mn = "UTCOMMA.BLOCK16";
        else if (mx && !strcmp(k, "mxf8f6f4.block_scale.scale_vec::1X"))
            mn = "UTCQMMA";
        else if (mx && !strcmp(k, "mxf4.block_scale.scale_vec::2X"))
            mn = "UTCOMMA";
        if (!mn || arg(s, st, 1)->kind != PX_O_REG || arg(s, st, 2)->kind != PX_O_REG) {
            fail(s, "tcgen05.mma of a kind not selected yet", st);
            return 1;
        }
        pen = V(s, st, na - 1);
        l = t5_loop(s, &p0, &p1);
        if (pen.kind == 1)
            E(s, pen.imm ? "VOTEU.ANY UP0, PT" : "VOTEU.ANY UP0, !PT", 0);
        else
            E(s, "VOTEU.ANY UP0, $0", 1, pen);
        E(s, "UMOV UR70, URZ", 0);
        t5_bc(s, p1, 64, "", V(s, st, 1));
        t5_bc(s, p1, 65, "h", V(s, st, 1));
        t5_bc(s, p1, 66, "", V(s, st, 2));
        t5_bc(s, p1, 67, "h", V(s, st, 2));
        t5_bc(s, p1, 68, "", t5_addr(s, st, 0));
        t5_bc(s, p1, 71, "", VR(s, st, 3, PX_R_B32));
        if (mx) {
            t5_bc(s, p1, 72, "", t5_addr(s, st, 4));
            t5_bc(s, p1, 73, "", t5_addr(s, st, 5));
        }
        {
            char f[160];
            sprintf(f, "%s gdesc[UR64], gdesc[UR66], tmem[UR68], tmem[UR70], idesc[UR71], %sUP0", mn, mx ? "tmem[UR72], " : "");
            t5_end(s, p0, p1, l, f);
        }
        return 1;
    }
    if (!strcmp(n, "tcgen05.commit.cta_group::1.mbarrier::arrive::one.shared::cluster.b64") && na == 1) {
        struct val ad = t5_addr(s, st, 0);
        l = t5_loop(s, &p0, &p1);
        t5_bc(s, p1, 68, "", ad);
        t5_end(s, p0, p1, l, "UTCBAR [UR68], URZ");
        return 1;
    }
    if (!strcmp(n, "tcgen05.cp.cta_group::1.32x128b.warpx4") && na == 2 && arg(s, st, 1)->kind == PX_O_REG) {
        struct val ad = t5_addr(s, st, 0);
        l = t5_loop(s, &p0, &p1);
        t5_bc(s, p1, 68, "", ad);
        t5_bc(s, p1, 64, "", V(s, st, 1));
        t5_bc(s, p1, 65, "h", V(s, st, 1));
        t5_end(s, p0, p1, l, "UTCCP.T.S.4x32dp128bit tmem[UR68], gdesc[UR64]");
        return 1;
    }
    if (!strncmp(n, "tcgen05.ld.sync.aligned.32x32b.x", 32) && !strcmp(n + strspn(n + 32, "0123456789") + 32, ".b32") && na == 2) {
        /* x4 at a time (px's registers come four together at most), the address the same in the warp */
        const struct px_opnd *vec = arg(s, st, 0), *a = arg(s, st, 1);
        int nr = atoi(n + 32), j, q;
        static const char *const out4[] = {"MOV @0, $1", "MOV @0, $1x", "MOV @0, $1y", "MOV @0, $1z"};
        struct val parts[32];
        if (!vec || vec->kind != PX_O_VEC || vec->n != nr || nr % 4 || nr > 128 || !a || a->kind != PX_O_MEM || a->reg < 0) {
            fail(s, "tcgen05.ld of a shape not selected yet", st);
            return 1;
        }
        for (j = 1; j <= nr; j++)
            if (vec[j].kind != PX_O_REG) {
                fail(s, "tcgen05.ld into what is not a register", st);
                return 1;
            }
        E(s, "R2UR UR69, $0", 1, R(s->rb + a->reg));
        for (j = 0; j < nr / 4; j++) {
            char f[80];
            long off = a->off + 4 * j;
            parts[j] = R(newv(s, PX_R_B128));
            if (off)
                sprintf(f, "LDTM.x4 @0, tmem[UR69+0x%lx] %%w1", off);
            else
                sprintf(f, "LDTM.x4 @0, tmem[UR69] %%w1");
            E(s, f, 1, parts[j]);
        }
        E(s, "NOP %b1", 0);
        for (j = 0; j < nr / 4; j++)
            for (q = 0; q < 4; q++)
                E(s, out4[q], 2, R(s->rb + vec[1 + 4 * j + q].reg), parts[j]);
        return 1;
    }
    if (!strcmp(n, "mbarrier.expect_tx.shared::cta.b64") && na == 2) {
        /* (bytes expected, no arrival) */
        {   /* (each operand made in turn: the order of a call's arguments is the host compiler's) */
            struct val a0 = t5_addr(s, st, 0), a1 = VR(s, st, 1, PX_R_B32);
            E(s, "SYNCS.ARRIVE.TRANS64.RED.A0TR RZ, [$0+URZ], $1 %r1", 2, a0, a1);
        }
        E(s, "NOP %b1", 0);
        return 1;
    }
    /* The tensor memory accelerator (TMA) and the bulk copies, from one thread as the products above: UR64 the
       shared address, then (loads) the barrier's, then the coordinates; UR74 the tensor map's (global) address.
       commit_group is UTMACMDFLUSH, which holds counter 1 until the group is done (the table has DEPBAR on SB0 and SB1 only; SB0 is cp.async's); wait_group n waits for it. */
    if (!strncmp(n, "cp.async.bulk.tensor.", 21) && n[21] >= '1' && n[21] <= '5' && !strncmp(n + 22, "d.", 2)) {
        const char *r = n + 24;
        int dim = n[21] - '0', ld = !strncmp(r, "shared::cluster.global.", 23), j;
        const struct px_opnd *map = arg(s, st, ld ? 1 : 0), *cv = arg(s, st, ld ? 2 : 1);
        char f[80];
        struct val sm, mb;
        if (ld)
            r += 23;
        else if (!strncmp(r, "global.shared::cta.", 19))
            r += 19;
        else
            r = "?";
        if (!strncmp(r, "tile.", 5))
            r += 5;
        if (strcmp(r, ld ? "mbarrier::complete_tx::bytes" : "bulk_group") || na != (ld ? 4 : 3) || !map || map->kind != PX_O_MEM ||
            map->reg < 0 || map->off || !cv || cv->kind != PX_O_VEC || cv->n != dim) {
            fail(s, "cp.async.bulk.tensor of a kind not selected yet", st);
            return 1;
        }
        for (j = 1; j <= dim; j++)
            if (cv[j].kind != PX_O_REG && cv[j].kind != PX_O_IMM) {
                fail(s, "cp.async.bulk.tensor: a coordinate that is not a register", st);
                return 1;
            }
        sm = t5_addr(s, st, ld ? 0 : 2);
        mb = ld ? t5_addr(s, st, 3) : I(0);
        {
            struct val cr[5];
            for (j = 0; j < dim; j++) {
                if (cv[j + 1].kind == PX_O_IMM) {
                    cr[j] = R(newv(s, PX_R_B32));
                    E(s, "MOV @0, $1", 2, cr[j], I(cv[j + 1].v & 0xffffffffUL));
                } else
                    cr[j] = R(s->rb + cv[j + 1].reg);
            }
            l = t5_loop(s, &p0, &p1);
            t5_bc(s, p1, 64, "", sm);
            if (ld)
                t5_bc(s, p1, 65, "", mb);
            for (j = 0; j < dim; j++)
                t5_bc(s, p1, 65 + ld + j, "", cr[j]);
            t5_bc(s, p1, 74, "", R(s->rb + map->reg));
            t5_bc(s, p1, 75, "h", R(s->rb + map->reg));
        }
        sprintf(f, "%s.%dD [UR64], [UR74]", ld ? "UTMALDG" : "UTMASTG", dim);
        t5_end(s, p0, p1, l, f);
        return 1;
    }
    if ((!strcmp(n, "cp.async.bulk.shared::cluster.global.mbarrier::complete_tx::bytes") && na == 4) ||
        (!strcmp(n, "cp.async.bulk.global.shared::cta.bulk_group") && na == 3)) {
        /* [shared], [global], bytes, [barrier] / [global], [shared], bytes: the bytes / 16 in UR72 */
        int ld = n[14] == 's';
        const struct px_opnd *g = arg(s, st, ld ? 1 : 0);
        struct val sm = t5_addr(s, st, ld ? 0 : 1), mb = ld ? t5_addr(s, st, 3) : I(0), sz = R(newv(s, PX_R_B32));
        if (!g || g->kind != PX_O_MEM || g->reg < 0 || g->off) {
            fail(s, "cp.async.bulk: a global address that is not a register", st);
            return 1;
        }
        if (isimm(s, st, 2))
            E(s, "MOV @0, $1", 2, sz, I((V(s, st, 2).imm >> 4) & 0xffff));
        else {
            E(s, "SHF.R.U32.HI @0, RZ, 0x4, $1", 2, sz, V(s, st, 2));
            E(s, "LOP3.LUT @0, $0, 0xffff, RZ, 0xc0, !PT", 1, sz);
        }
        l = t5_loop(s, &p0, &p1);
        t5_bc(s, p1, 64, "", sm);
        if (ld)
            t5_bc(s, p1, 65, "", mb);
        t5_bc(s, p1, 72, "", sz);
        t5_bc(s, p1, 74, "", R(s->rb + g->reg));
        t5_bc(s, p1, 75, "h", R(s->rb + g->reg));
        t5_end(s, p0, p1, l, ld ? "UBLKCP.S.G [UR64], [UR74], UR72" : "UBLKCP.G.S [UR74], [UR64], UR72");
        return 1;
    }
    if (!strcmp(n, "cp.async.bulk.commit_group") && na == 0) {
        E(s, "UTMACMDFLUSH %r1", 0);
        return 1;
    }
    if ((!strcmp(n, "cp.async.bulk.wait_group") || !strcmp(n, "cp.async.bulk.wait_group.read")) && na == 1 && isimm(s, st, 0) &&
        V(s, st, 0).imm < 63) {
        char f[40];
        sprintf(f, "DEPBAR.LE SB1, 0x%x", (unsigned)V(s, st, 0).imm);
        E(s, f, 0);
        if (n[24] != '.')
            E(s, "CCTL.IVALL", 0);
        return 1;
    }
    fail(s, "tcgen05: a statement not selected yet", st);
    return 1;
}

static void sel(struct is *s, const struct px_stmt *st)
{
    struct opw o;
    const char *op, *t;
    char fmt[160];
    int ftz, na = nargs(s, st), spk;
    const char *spmn = 0;
    words(st->name, &o);
    op = o.w[0];
    t = last(&o);
    ftz = has(&o, "ftz");
    if (s->mshl && s->mshl[st - s->f->st]) {
        /* (mshl_plan: the product goes into the shift after it) */
        int n = s->mshl[st - s->f->st];
        if (n > 0) {
            const struct px_stmt *m = &s->f->st[n - 1];
            unsigned long k = (unsigned long)V(s, m, 2).imm << V(s, st, 2).imm;
            struct val a = VR(s, m, 1, PX_R_B64), tmp = R(newv(s, PX_R_B64));
            sprintf(fmt, "IMAD.WIDE.U32 @0, $1, 0x%lx, RZ", k);
            E(s, fmt, 2, tmp, a);
            sprintf(fmt, "IMAD @0h, $1h, 0x%lx, $0h", k);
            E(s, fmt, 2, tmp, a);
            E(s, "MOV.64 @0, $1", 2, V(s, st, 0), tmp);
        }
        return;
    }
    if (s->fuse && s->fuse[st - s->f->st]) {
        int n = s->fuse[st - s->f->st], sub, d64 = !strcmp(t, "f64"), kind = d64 ? PX_R_B64 : PX_R_F32, own;
        const struct px_stmt *m;
        if (n < 0)
            return; /* (the product: part of the sums that use it) */
        m = &s->f->st[n - 1];
        fuse_kind(st->name, &sub);
        own = arg(s, st, 1)->kind == PX_O_REG && arg(s, st, 1)->reg == arg(s, m, 0)->reg ? 1 : 2;
        /* a * b + c, a * b - c, c - a * b */
        sprintf(fmt, "%s%s @0, %s$1, $2, %s$3", d64 ? "DFMA" : "FFMA", ftz ? ".FTZ" : "", sub && own == 2 ? "-" : "", sub && own == 1 ? "-" : "");
        {   /* (each operand made in turn: the order of a call's arguments is the host compiler's) */
            struct val a1 = VR(s, m, 1, kind), a2 = VR(s, m, 2, kind), a3 = VR(s, st, 3 - own, kind);
            E(s, fmt, 4, V(s, st, 0), a1, a2, a3);
        }
        return;
    }

    if (!strcmp(op, "ret")) {
        if (s->depth) {
            struct px_minsn *mi = E(s, "BRA", 0);
            mi->target = s->retlab;
            return;
        }
        if (!s->f->entry) {
            fail(s, "ret in a function that is not a kernel and not called from one", st);
            return;
        }
        E(s, "EXIT", 0);
        return;
    }
    /* A call: the function's statements here, with registers and labels of their own. What the caller put in
       its .param variables is in the frame, and the function's parameters and results are those places. */
    if (!strcmp(op, "call") && !st->guard) {
        const struct px_opnd *a0 = arg(s, st, 0), *fn = a0 && a0->kind == PX_O_LIST ? arg(s, st, 1) : a0;
        const struct px_opnd *rets = a0 && a0->kind == PX_O_LIST ? a0 : 0, *args = arg(s, st, rets ? 2 : 1);
        const struct px_module *cm = 0;
        const struct px_func *cf = fn && fn->kind == PX_O_SYM ? callee(s, fn->sym, &cm) : 0;
        struct is sv;
        struct px_minsn *mi;
        long tot;
        int i, nb0 = s->nbind;
        long offs[40];
        /* vprintf, which is the driver's: what the caller stored in the two .param variables goes into two
           registers, and "XCALL result, format, arguments, <the place of the address in bank 4>" is made the
           call itself by px_ra, when the machine registers are known (ra_xcall). PX_NOXCALL: refused. */
        if (!cf && fn && fn->kind == PX_O_SYM && !strcmp(fn->sym, "vprintf") && px_isel_xslot && args && args->kind == PX_O_LIST && args->n == 2 &&
            (!rets || rets->n <= 1) && !getenv("PX_NOXCALL")) {
            long slot = px_isel_xslot(fn->sym), po[3];
            struct val pv[3];
            po[0] = rets && rets->n == 1 && rets[1].kind == PX_O_SYM ? bound(s, rets[1].sym) : -1;
            po[1] = args[1].kind == PX_O_SYM ? bound(s, args[1].sym) : -1;
            po[2] = args[2].kind == PX_O_SYM ? bound(s, args[2].sym) : -1;
            if (slot >= 0 && po[1] >= 0 && po[2] >= 0 && (po[0] >= 0 || !rets || !rets->n)) {
                pv[0] = R(newv(s, PX_R_B32));
                for (i = 1; i < 3; i++) {
                    char f2[60];
                    pv[i] = R(newv(s, PX_R_B64));
                    if (po[i])
                        sprintf(f2, "LDL.64 @0, [R1+0x%lx]", po[i]);
                    else
                        sprintf(f2, "LDL.64 @0, [R1]");
                    E(s, f2, 1, pv[i]);
                }
                {
                    char f2[60];
                    sprintf(f2, "XCALL @0, $1, $2, 0x%lx", slot);
                    E(s, f2, 3, pv[0], pv[1], pv[2]);
                    if (po[0] >= 0) {
                        if (po[0])
                            sprintf(f2, "STL [R1+0x%lx], $0", po[0]);
                        else
                            sprintf(f2, "STL [R1], $0");
                        E(s, f2, 1, pv[0]);
                    }
                }
                return;
            }
        }
        if (!cf || (args && args->kind != PX_O_LIST)) {
            fail(s, "a call of a function that is not defined here", st);
            return;
        }
        if (s->depth >= 11 || (rets ? rets->n : 0) != cf->nret || (args ? args->n : 0) != cf->npar || cf->nret + cf->npar > 40) {
            fail(s, "a call too deep, or with other parameters than the function has", st);
            return;
        }
        /* A function that calls itself (through others too) stands in itself, as any call does, up to three
           deep; a call deeper than that is a trap, since there is no stack of return addresses here. (ufsm's
           __math_scale calls itself once, with the sign changed.) PX_NORECUR: such a kernel is refused. */
        {
            int seen = 0;
            for (i = 0; i <= s->depth; i++)
                seen += s->stack[i] == cf;
            if (seen && (getenv("PX_NORECUR") || s->depth >= 9)) {
                fail(s, "a function that calls itself: not selected yet", st);
                return;
            }
            if (seen >= 3) {
                E(s, "BPT.TRAP 0x1", 0);
                return;
            }
        }
        for (i = 0; i < cf->nret + cf->npar; i++) {
            const struct px_opnd *q = i < cf->nret ? &rets[1 + i] : &args[1 + i - cf->nret];
            offs[i] = q->kind == PX_O_SYM ? bound(s, q->sym) : -1;
            if (offs[i] < 0) {
                fail(s, "a call's operand that is not a .param variable declared before it", st);
                return;
            }
        }
        if (s->nbind + cf->nret + cf->npar > PX_NBIND - 6) {
            fail(s, "too many parameter variables alive", st);
            return;
        }
        sv = *s;
        for (i = 0; i < cf->nret + cf->npar; i++) {
            s->bind[s->nbind].name = i < cf->nret ? cf->ret[i].name : cf->par[i - cf->nret].name;
            s->bind[s->nbind].sz = 0;
            s->bind[s->nbind++].off = offs[i];
        }
        s->f = cf;
        s->m = cm;
        s->depth++;
        s->stack[s->depth] = cf;
        s->rb = s->o->nv;
        for (i = 0; i < cf->nreg; i++)
            (void)newv(s, cf->reg[i].kind);
        s->lb = s->o->nlab;
        s->o->nlab += cf->nst;
        s->retlab = s->o->nlab++;
        (void)local_off(s, "", &tot);
        /* (the called function's .local variables begin at a multiple of 16, as its depot's .align 16 asks: the
           .param variables before it, 4 bytes each for a .b32, left the top at a multiple of 4, and the f64
           arrays of ultra's geometry kernel sg_cell_k, read through generic pointers, faulted "misaligned
           address" at R1 + 0x1d4) */
        s->top = (s->top + 15) / 16 * 16;
        s->fb = s->top;
        s->top += tot;
        body(s);
        mi = newi(s);
        mi->label = s->retlab;
        /* back in the caller (what was made stays: instructions, registers, labels, the frame's top, a failure) */
        s->f = sv.f;
        s->m = sv.m;
        s->depth = sv.depth;
        s->rb = sv.rb;
        s->lb = sv.lb;
        s->retlab = sv.retlab;
        s->fb = sv.fb;
        s->nbind = nb0;
        return;
    }
    /* the .param variables of a call, and a called function's parameters: in the frame */
    if ((!strcmp(op, "ld") || !strcmp(op, "st")) && has(&o, "param") && o.n == 3) {
        int ld = op[0] == 'l';
        const struct px_opnd *a = arg(s, st, ld ? 1 : 0);
        long off = a && a->kind == PX_O_MEM && a->reg < 0 && a->sym ? bound(s, a->sym) : -1;
        if (off >= 0 || (a && a->kind == PX_O_MEM && a->reg >= 0 && s->depth)) {
            struct val x = ld ? V(s, st, 0) : VR(s, st, 1, is64(t) ? PX_R_B64 : PX_R_B32);
            if (!ld && x.kind == 2 && is64(t)) {
                x = R(newv(s, PX_R_B64));
                E(s, "MOV ^0, RZ", 1, x);
                E(s, "MOV @0h, RZ", 1, x);
            }
            if (off >= 0) {
                if (off + a->off)
                    sprintf(fmt, ld ? "LDL%s @0, [R1+0x%lx]" : "STL%s [R1+0x%lx], $0", sfx_ld(t), off + a->off);
                else
                    sprintf(fmt, ld ? "LDL%s @0, [R1]" : "STL%s [R1], $0", sfx_ld(t));
                E(s, fmt, 1, x);
            } else {
                char offs2[40];
                offs2[0] = 0;
                if (a->off)
                    sprintf(offs2, a->off < 0 ? "-0x%lx" : "+0x%lx", a->off < 0 ? -a->off : a->off);
                sprintf(fmt, ld ? "LDL%s @0, [$1%s]" : "STL%s [$1%s], $0", sfx_ld(t), offs2);
                E(s, fmt, 2, x, R(s->rb + a->reg));
            }
            return;
        }
    }
    if (!strcmp(op, "bra")) {
        const struct px_opnd *a = arg(s, st, 0);
        struct px_minsn *mi;
        int l = a && a->kind == PX_O_SYM ? label_of(s, a->sym, (int)(st - s->f->st)) : -1;
        if (l < 0) {
            fail(s, "a branch to something that is not a label of the function", st);
            return;
        }
        mi = E(s, "BRA", 0);
        mi->target = l;
        return;
    }
    if (!strcmp(op, "ld") && has(&o, "param") && !s->depth && arg(s, st, 1) && arg(s, st, 1)->kind == PX_O_MEM && arg(s, st, 1)->reg >= 0) {
        /* (through the address of a kernel's parameter: its place among the parameters) */
        const struct px_opnd *a = arg(s, st, 1);
        sprintf(fmt, "LDC%s @0, c[0x0][$1+0x%lx]", sfx_ld(t), PX_CB0 + a->off);
        E(s, fmt, 2, V(s, st, 0), R(s->rb + a->reg));
        return;
    }
    if (!strcmp(op, "ld") && has(&o, "param")) {
        const struct px_opnd *a = arg(s, st, 1);
        long size = 0, off = a && a->kind == PX_O_MEM && a->sym ? param_off(s, a->sym, &size) : -1;
        if (off < 0) {
            fail(s, "a parameter that is not the function's", st);
            return;
        }
        sprintf(fmt, "LDC%s @0, c[0x0][0x%lx]", sfx_ld(t), PX_CB0 + off + a->off);
        E(s, fmt, 1, V(s, st, 0));
        return;
    }
    if ((!strcmp(op, "ld") || !strcmp(op, "st")) && (has(&o, "global") || o.n == 2) && !has(&o, "v2") && !has(&o, "v4")) {
        int ld = op[0] == 'l', glob = has(&o, "global");
        const struct px_opnd *a = arg(s, st, ld ? 1 : 0);
        struct val x = V(s, st, ld ? 0 : 1), base;
        char offs[40];
        if (a && a->kind == PX_O_MEM && a->reg < 0 && a->sym) {
            /* (a global variable named in the address: its address from bank 4 first) */
            long slot = -1;
            int i, isg = 0;
            for (i = 0; i < s->m->nvar && !isg; i++)
                if (strstr(s->m->var[i].space, ".global")) {
                    slot++;
                    isg = !strcmp(s->m->var[i].name, a->sym);
                }
            if (isg)
                slot = px_isel_gslot ? px_isel_gslot(a->sym) : slot * 8;
            if (!isg || slot < 0) {
                fail(s, "an address that is not a register", st);
                return;
            }
            base = R(newv(s, PX_R_B64));
            if (slot) {
                sprintf(fmt, "LDC.64 @0, c[0x4][0x%lx]", slot);
                E(s, fmt, 1, base);
            } else {
                struct val z = R(newv(s, PX_R_B32));
                E(s, "MOV @0, 0x0", 1, z);
                E(s, "LDC.64 @0, c[0x4][$1]", 2, base, z);
            }
        } else if (!a || a->kind != PX_O_MEM || a->reg < 0) {
            fail(s, "an address that is not a register", st);
            return;
        } else
            base = R(s->rb + a->reg);
        if (x.kind == 1)
            x = VR(s, st, 1, is64(t) ? PX_R_B64 : PX_R_B32);
        offs[0] = 0;
        if (a->off)
            sprintf(offs, a->off < 0 ? "-0x%lx" : "+0x%lx", a->off < 0 ? -a->off : a->off);
        s->o->uses_desc = 1;
        if (ld)
            sprintf(fmt, "LD%s.E%s%s @0, desc[UR4][$1.64%s]", glob ? "G" : "", sfx_ld(t), glob ? nc_sfx(st) : "", offs);
        else
            sprintf(fmt, "ST%s.E%s desc[UR4][$1.64%s], $0", glob ? "G" : "", sfx_ld(t), offs);
        E(s, fmt, 2, x, base);
        return;
    }
    if (!strcmp(op, "mov")) {
        const struct px_opnd *a = arg(s, st, 1);
        /* "mov.b32 {a, b}, r": the halves of a word, the lower one first (the two f16 of an f16x2, each read
           by cvt.f32.f16 - ultra's fp4 kernels). A 16-bit register holds a whole word and who reads it takes
           its lower half, so a is r and b is r shifted down; cl_fold then has "HADD2.F32 d, -RZ, r.H1_H1" read
           the upper half where it is and the shift goes with cleanup's dead ones, as ptxas has it. */
        {
            const struct px_opnd *vec = st->nop > 0 ? &s->f->op[st->op0] : 0;
            if (na == 2 && !strcmp(st->name, "mov.b32") && vec && vec->kind == PX_O_VEC && vec->n == 2 && st->nop == 4 && vec[1].kind == PX_O_REG &&
                vec[2].kind == PX_O_REG && vec[1].reg2 < 0 && vec[2].reg2 < 0 && !vec[1].neg && !vec[2].neg && vec[1].reg != vec[2].reg && a &&
                a->kind == PX_O_REG && a->reg2 < 0 && !a->neg && a->reg != vec[1].reg && a->reg != vec[2].reg) {
                struct val r = R(s->rb + a->reg);
                E(s, "MOV @0, $1", 2, R(s->rb + vec[1].reg), r);
                E(s, "SHF.R.U32.HI @0, RZ, 0x10, $1", 2, R(s->rb + vec[2].reg), r);
                return;
            }
        }
        if (a && a->kind == PX_O_SREG) {
            static const char *const sr[][2] = {{"%tid.x", "SR_TID.X"}, {"%tid.y", "SR_TID.Y"}, {"%tid.z", "SR_TID.Z"},
                                                {"%ctaid.x", "SR_CTAID.X"}, {"%ctaid.y", "SR_CTAID.Y"}, {"%ctaid.z", "SR_CTAID.Z"},
                                                {"%laneid", "SR_LANEID"}, {"%cluster_ctarank", "SR_CgaCtaId"},
                                                {"%globaltimer_lo", "SR_GLOBALTIMERLO"}, {"%globaltimer_hi", "SR_GLOBALTIMERHI"}, {0, 0}};
            static const char *const cb120[][2] = {{"%ntid.x", "0x360"}, {"%ntid.y", "0x364"}, {"%ntid.z", "0x368"},
                                                   {"%nctaid.x", "0x370"}, {"%nctaid.y", "0x374"}, {"%nctaid.z", "0x378"}, {0, 0}};
            static const char *const cb8x[][2] = {{"%ntid.x", "0x0"}, {"%ntid.y", "0x4"}, {"%ntid.z", "0x8"},
                                                  {"%nctaid.x", "0xc"}, {"%nctaid.y", "0x10"}, {"%nctaid.z", "0x14"}, {0, 0}};
            const char *const(*cb)[2] = SASS_SM8X ? cb8x : cb120;
            int k;
            if (SASS_SM8X && (!strcmp(a->sym, "%cluster_ctarank") || !strcmp(a->sym, "%cluster_nctarank"))) {
                fail(s, "sm_8x: no clusters", st);
                return;
            }
            if (SASS_SM8X && !strcmp(a->sym, "%dynamic_smem_size")) {
                E(s, "LDC @0, c[0x0][0x2c]", 1, V(s, st, 0));
                return;
            }
            for (k = 0; sr[k][0]; k++)
                if (!strcmp(a->sym, sr[k][0])) {
                    sprintf(fmt, "S2R @0, %s", sr[k][1]);
                    E(s, fmt, 1, V(s, st, 0));
                    return;
                }
            for (k = 0; cb[k][0]; k++)
                if (!strcmp(a->sym, cb[k][0])) {
                    sprintf(fmt, "LDC @0, c[0x0][%s]", cb[k][1]);
                    E(s, fmt, 1, V(s, st, 0));
                    return;
                }
            if (!strcmp(a->sym, "%dynamic_smem_size")) {
                struct val tt = R(newv(s, PX_R_B32));
                E(s, "CS2R.32 @0, SR_CgaSize", 1, tt);
                E(s, "IMAD @0, $0, -0xa0, RZ", 1, tt);
                E(s, "LDC @0, c[0x0][$1+0x2ac]", 2, V(s, st, 0), tt);
                return;
            }
            if (!strcmp(a->sym, "%cluster_nctarank")) {
                struct val tt = R(newv(s, PX_R_B32));
                E(s, "CS2R.32 @0, SR_CgaSize", 1, tt);
                E(s, "IMAD @0, $0, -0xa0, RZ", 1, tt);
                E(s, "LDC @0, c[0x0][$1+0x2cc]", 2, V(s, st, 0), tt);
                return;
            }
            if (!strcmp(a->sym, "%clock64") || !strcmp(a->sym, "%clock")) {
                /* (the SM's cycle counter, as ptxas reads it: CS2R of SR_CLOCKLO, 64 bits or the lower 32 - nwc's
                   profiler calibrates with a kernel that reads it) */
                E(s, a->sym[6] ? "CS2R @0, SR_CLOCKLO" : "CS2R.32 @0, SR_CLOCKLO", 1, V(s, st, 0));
                return;
            }
            if (!strcmp(a->sym, "%globaltimer")) {
                /* (nanoseconds, 64 bits: the upper half read before and after the lower one; where it changed
                   in between the lower one went round, and 0 is taken for it - nwc's search times kernels so) */
                struct val h1 = R(newv(s, PX_R_B32)), lo = R(newv(s, PX_R_B32)), h2 = R(newv(s, PX_R_B32)), p = R(newv(s, PX_R_PRED)), d = V(s, st, 0);
                E(s, "S2R @0, SR_GLOBALTIMERHI", 1, h1);
                E(s, "S2R @0, SR_GLOBALTIMERLO", 1, lo);
                E(s, "S2R @0, SR_GLOBALTIMERHI", 1, h2);
                E(s, "ISETP.NE.U32.AND @0, PT, $1, $2, PT", 3, p, h1, h2);
                E(s, "SEL @0, RZ, $1, $2", 3, lo, lo, p);
                E(s, "MOV ^0, $1", 2, d, lo);
                E(s, "MOV @0h, $1", 2, d, h2);
                return;
            }
            fail(s, "a special register not selected yet", st);
            return;
        }
        if (a && a->kind == PX_O_SYM) {
            /* the address of a variable in shared memory: its place, and the block's number in the upper byte */
            long off = shared_off(s, a->sym), tot, loff = local_off(s, a->sym, &tot);
            struct val tmp, d = V(s, st, 0);
            if (loff < 0 && bound(s, a->sym) < 0 && !s->depth && is64(t)) {
                long psz = 0, po = param_off(s, a->sym, &psz);
                if (po >= 0) {
                    /* the address of a kernel's parameter: its place among the parameters (ld.param adds the rest) */
                    E(s, "MOV ^0, $1", 2, d, I((px_u64)(po + a->off)));
                    E(s, "MOV @0h, RZ", 1, d);
                    return;
                }
            }
            if (loff < 0 && bound(s, a->sym) >= 0) {
                /* (the address of a parameter in the frame) */
                loff = bound(s, a->sym) - s->fb;
            }
            if (loff >= 0) {
                /* a local variable: R1 is the frame's lowest address (in local memory: 32 bits) */
                loff += s->fb;
                if (loff + a->off)
                    E(s, "IADD @0, R1, $1", 2, d, I((px_u64)(loff + a->off)));
                else
                    E(s, "MOV ^0, R1", 1, d);
                if (is64(t))
                    E(s, "MOV @0h, RZ", 1, d);
                return;
            }
            if (off < 0 && is64(t)) {
                /* a global variable: its address is in constant bank 4; a constant: its place in bank 3 */
                long slot = -1, coff = 0;
                int i, isg = 0, isc = 0;
                for (i = 0; i < s->m->nvar; i++) {
                    const struct px_var *v = &s->m->var[i];
                    long esz = strstr(v->type, "64") ? 8 : strstr(v->type, "32") ? 4 : strstr(v->type, "16") ? 2 : 1;
                    long al = v->align ? (long)v->align : esz;
                    if (strstr(v->space, ".global")) {
                        slot++;
                        if (!strcmp(v->name, a->sym)) {
                            isg = 1;
                            break;
                        }
                    } else if (strstr(v->space, ".const")) {
                        coff = (coff + al - 1) / al * al;
                        if (!strcmp(v->name, a->sym)) {
                            isc = 1;
                            break;
                        }
                        coff += esz * (v->count ? (long)v->count : 1);
                    }
                }
                if (isg) {
                    slot = px_isel_gslot ? px_isel_gslot(a->sym) : slot * 8;
                    if (slot < 0) {
                        fail(s, "a global variable the cubin has no place for", st);
                        return;
                    }
                    if (slot) {
                        sprintf(fmt, "LDC.64 @0, c[0x4][0x%lx]", slot);
                        E(s, fmt, 1, d);
                    } else {
                        /* (the first place is read through a register holding 0, as ptxas does) */
                        struct val z = R(newv(s, PX_R_B32));
                        E(s, "MOV @0, 0x0", 1, z);
                        E(s, "LDC.64 @0, c[0x4][$1]", 2, d, z);
                    }
                    if (a->off)
                        E(s, "IADD.64 @0, $0, $1", 2, d, I((px_u64)a->off));
                    return;
                }
                if (isc) {
                    if (px_isel_cplace && px_isel_cplace(a->sym) >= 0)
                        coff = px_isel_cplace(a->sym);
                    E(s, "MOV ^0, $1", 2, d, I((px_u64)(coff + a->off)));
                    E(s, "MOV @0h, RZ", 1, d);
                    return;
                }
            }
            tmp = R(newv(s, PX_R_B32));
            if (off < 0) {
                fail(s, "the address of something that is not a shared variable: not selected yet", st);
                return;
            }
            if (s->shb >= 0) {
                s->shused = 1;
                E(s, "IADD @0, $1, $2", 3, d, R(s->shb), I((px_u64)(off + a->off) & 0xffffffffUL));
            } else if (SASS_SM8X) {
                E(s, "MOV @0, $1", 2, d, I((px_u64)(off + a->off) & 0xffffffffUL));
            } else {
                E(s, "S2R @0, SR_CgaCtaId", 1, tmp);
                E(s, "MOV @0, $1", 2, d, I((px_u64)(off + a->off)));
                E(s, "LEA @0, $1, $0, 0x18", 2, d, tmp);
            }
            if (is64(t))
                E(s, "MOV @0h, RZ", 1, d);
            return;
        }
        if (is64(t)) {
            struct val x = V(s, st, 1);
            if (x.kind == 1) {
                E(s, "MOV ^0, $1", 2, V(s, st, 0), I(x.imm & 0xffffffffUL));
                E(s, "MOV @0h, $1", 2, V(s, st, 0), I(x.imm >> 32));
            } else
                E(s, "MOV.64 @0, $1", 2, V(s, st, 0), x);
            return;
        }
        if (!strcmp(t, "pred")) {
            /* (a predicate's copy - "mov.pred %p16, %p0", as the front end writes an "if" around arithmetic
               now: there is no MOV between predicates, the value and-ed with PT) */
            struct val x = V(s, st, 1);
            if (x.kind == 1)
                E(s, x.imm ? "PLOP3.LUT @0, PT, PT, PT, PT, 0x80, 0x8" : "PLOP3.LUT @0, PT, PT, PT, PT, 0x0, 0x8", 1, V(s, st, 0));
            else
                E(s, "PLOP3.LUT @0, PT, $1, PT, PT, 0x80, 0x8", 2, V(s, st, 0), x);
            return;
        }
        E(s, "MOV @0, $1", 2, V(s, st, 0), V(s, st, 1));
        return;
    }
    if (na == 3 && (!strcmp(op, "and") || !strcmp(op, "or") || !strcmp(op, "xor")) && !strcmp(t, "b32")) {
        sprintf(fmt, "LOP3.LUT @0, $1, $2, RZ, %s, !PT", op[0] == 'a' ? "0xc0" : op[0] == 'o' ? "0xfc" : "0x3c");
        E(s, fmt, 3, V(s, st, 0), VR(s, st, 1, PX_R_B32), V(s, st, 2));
        return;
    }
    if (na == 3 && (!strcmp(op, "add") || !strcmp(op, "sub")) && (!strcmp(t, "s32") || !strcmp(t, "u32") || is64(t)) && strcmp(t, "f64")) {
        int w64 = is64(t), sub = op[0] == 's', side;
        struct val b = V(s, st, 2);
        /* a + (c << k), 64 bits, the shift of c read by this sum alone and made in the same straight line:
           "LEA lo, P, c, a, k; LEA.HI.X hi, c, a.hi, c.hi, k, P", as ptxas has it, and the shift's two
           instructions go with nothing left to read them. Only with PX_LEA64: fewer instructions (25
           such pairs in ufsm's head forward kernel) and slower, 18.35 ms for 17.13 */
        for (side = 2; side >= 1 && w64 && !sub; side--) {
            const struct px_stmt *d = lea64_shift(s, st, side);
            if (d) {
                struct val tmp = R(newv(s, PX_R_B64)), cy = R(newv(s, PX_R_PRED)), cv = VR(s, d, 1, PX_R_B64), av = VR(s, st, 3 - side, PX_R_B64);
                px_u64 k = s->f->op[d->op0 + 2].v;
                E(s, "LEA ^0, @1, $2, $3, $4", 5, tmp, cy, cv, av, I(k));
                E(s, "LEA.HI.X @0h, $1, $2h, $1h, $3, $4", 5, tmp, cv, av, I(k), cy);
                E(s, "MOV.64 @0, $1", 2, V(s, st, 0), tmp);
                return;
            }
        }
        /* a + x where x is a 32-bit register widened in the same straight line (cvt.s64.s32 / cvt.u64.u32, x not
           written since): "IMAD.WIDE d, x, 0x1, a" (.U32 for the unsigned one), as ptxas makes an address of a base
           and an int index - the widening's upper half (SHF.R.S32.HI) and its register go where nothing else reads
           it. Where px_compile asks (px_isel_wide: it weighs both) or PX_WIDEADD */
        for (side = 2; side >= 1 && w64 && !sub && !px_isel_safe; side--) {
            int x = sx_src(s, st, side), u = 0;
            const struct px_opnd *oa = arg(s, st, 3 - side);
            if (x < 0)
                x = zx_src(s, st, side), u = 1;
            if (x < 0 || !oa || oa->kind != PX_O_REG)
                continue;
            px_isel_widecand++;
            if (!px_isel_wide && !getenv("PX_WIDEADD"))
                break;
            {
                struct val tmp = R(newv(s, PX_R_B64));
                E(s, u ? "IMAD.WIDE.U32 @0, $1, 0x1, $2" : "IMAD.WIDE @0, $1, 0x1, $2", 3, tmp, R(s->rb + x),
                  VR(s, st, 3 - side, PX_R_B64));
                E(s, "MOV.64 @0, $1", 2, V(s, st, 0), tmp);
            }
            return;
        }
        if (b.kind == 1) {
            if (w64 && (b.imm >> 31) != 0 && (b.imm >> 31) != ((px_u64)-1 >> 31))
                b = VR(s, st, 2, PX_R_B64); /* (does not fit a signed 32-bit constant) */
            else if (sub)
                b.imm = (px_u64)0 - b.imm;
            sprintf(fmt, "IADD%s @0, $1, %s$2", w64 ? ".64" : "", b.kind == 1 || !sub ? "" : "-");
        } else
            sprintf(fmt, "IADD%s @0, $1, %s$2", w64 ? ".64" : "", sub ? "-" : "");
        E(s, fmt, 3, V(s, st, 0), VR(s, st, 1, w64 ? PX_R_B64 : PX_R_B32), b);
        return;
    }
    if (na == 3 && !strcmp(op, "mul") && has(&o, "lo") && (!strcmp(t, "s32") || !strcmp(t, "u32"))) {
        E(s, "IMAD @0, $1, $2, RZ", 3, V(s, st, 0), VR(s, st, 1, PX_R_B32), V(s, st, 2));
        return;
    }
    if (na == 3 && !strcmp(op, "mul") && has(&o, "wide") && (!strcmp(t, "s32") || !strcmp(t, "u32"))) {
        sprintf(fmt, "IMAD.WIDE%s @0, $1, $2, RZ", t[0] == 'u' ? ".U32" : "");
        E(s, fmt, 3, V(s, st, 0), VR(s, st, 1, PX_R_B32), V(s, st, 2));
        return;
    }
    if (na == 3 && !strcmp(op, "shl") && !strcmp(t, "b32")) {
        E(s, "SHF.L.U32 @0, $1, $2, RZ", 3, V(s, st, 0), VR(s, st, 1, PX_R_B32), V(s, st, 2));
        return;
    }
    if (na == 3 && !strcmp(op, "shr") && (!strcmp(t, "u32") || !strcmp(t, "s32") || !strcmp(t, "b32"))) {
        /* (shr.b32 is the logical shift: nwc's fp8 pair decoder writes it in its asm) */
        sprintf(fmt, "SHF.R.%s.HI @0, RZ, $2, $1", t[0] == 's' ? "S32" : "U32");
        E(s, fmt, 3, V(s, st, 0), VR(s, st, 1, PX_R_B32), V(s, st, 2));
        return;
    }
    if (na == 3 && (!strcmp(op, "add") || !strcmp(op, "sub") || !strcmp(op, "mul")) && !strcmp(t, "f32")) {
        /* (a rounding other than to the nearest is part of the instruction) */
        const char *rnd = has(&o, "rz") ? ".RZ" : has(&o, "rm") ? ".RM" : has(&o, "rp") ? ".RP" : "";
        /* (a constant is the second operand itself, as ptxas has it: the first of a sum or a product
           changes places, what is taken away is the constant with the other sign) */
        int ka = 1, kb = 2, imm = !getenv("PX_NOFIMM");
        struct val b;
        if (imm && op[0] != 's' && isimm(s, st, 1) && !isimm(s, st, 2))
            ka = 2, kb = 1;
        if (imm && isimm(s, st, kb) && V(s, st, kb).imm) {
            b = V(s, st, kb);
            if (op[0] == 's')
                b.imm ^= 0x80000000UL;
            sprintf(fmt, "%s%s%s @0, $1, $2", op[0] == 'm' ? "FMUL" : "FADD", ftz ? ".FTZ" : "", rnd);
            /* (a product of a negation and a constant: of what was negated and the constant with the other sign -
               "neg.f32 t, y; mul.f32 r, t, c", the SiLU's exp(-y) of nwc's GN+SiLU staging; the negation was an
               FADD of its own, 76 in the loop of the bf16 dconv 48x48. PX_NONEGMUL) */
            if (op[0] == 'm' && !getenv("PX_NONEGMUL") && arg(s, st, ka) && arg(s, st, ka)->kind == PX_O_REG && arg(s, st, ka)->reg2 < 0) {
                const struct px_stmt *d = line_def(s->f, st, arg(s, st, ka)->reg);
                const struct px_opnd *q0 = d ? &s->f->op[d->op0] : 0;
                if (d && !d->guard && !strcmp(d->name, "neg.f32") && d->nop == 2 && q0[1].kind == PX_O_REG && q0[1].reg2 < 0 &&
                    line_def(s->f, st, q0[1].reg) == line_def(s->f, d, q0[1].reg)) {
                    b.imm ^= 0x80000000UL;
                    E(s, fmt, 3, V(s, st, 0), VR(s, d, 1, PX_R_F32), b);
                    return;
                }
            }
        } else {
            /* (a negation's result added or taken away: what was negated, with the other sign - recon's FFT columns,
               36 such FADDs gone) */
            const struct px_stmt *na_ = op[0] != 'm' ? neg_src(s, st, ka) : 0, *nb_ = op[0] != 'm' ? neg_src(s, st, kb) : 0;
            int sb = (op[0] == 's') ^ (nb_ != 0);
            b = nb_ ? VR(s, nb_, 1, PX_R_F32) : VR(s, st, kb, PX_R_F32);
            sprintf(fmt, "%s%s%s @0, %s$1, %s$2", op[0] == 'm' ? "FMUL" : "FADD", ftz ? ".FTZ" : "", rnd, na_ ? "-" : "", sb ? "-" : "");
            if (na_) {
                E(s, fmt, 3, V(s, st, 0), VR(s, na_, 1, PX_R_F32), b);
                return;
            }
        }
        E(s, fmt, 3, V(s, st, 0), VR(s, st, ka, PX_R_F32), b);
        return;
    }
    if (na == 4 && !strcmp(op, "fma") && !strcmp(t, "f32")) {
        sprintf(fmt, "FFMA%s%s @0, $1, $2, $3", ftz ? ".FTZ" : "", has(&o, "rz") ? ".RZ" : has(&o, "rm") ? ".RM" : has(&o, "rp") ? ".RP" : "");
        {
            /* (a constant that is added, or else one factor, is an operand itself) */
            int ka = 1, kb = 2, imm = !getenv("PX_NOFIMM"), nab, k;
            struct val b, c;
            const struct px_stmt *nd[4];
            nd[0] = 0;
            if (isimm(s, st, 1) && !isimm(s, st, 2))
                ka = 2, kb = 1;
            for (k = 1; k <= 3; k++)
                nd[k] = isimm(s, st, k) ? 0 : neg_src(s, st, k);
            if (imm && isimm(s, st, 3) && V(s, st, 3).imm) {
                c = V(s, st, 3);
                b = nd[kb] ? VR(s, nd[kb], 1, PX_R_F32) : VR(s, st, kb, PX_R_F32);
            } else {
                c = nd[3] ? VR(s, nd[3], 1, PX_R_F32) : VR(s, st, 3, PX_R_F32);
                b = imm && isimm(s, st, kb) && V(s, st, kb).imm ? V(s, st, kb) : nd[kb] ? VR(s, nd[kb], 1, PX_R_F32) : VR(s, st, kb, PX_R_F32);
            }
            /* (negations of the factors and of what is added: the product's sign and the addend's, as modifiers -
               recon's FFT columns, 39 such) */
            nab = (nd[ka] != 0) ^ (b.kind != 1 && nd[kb] != 0);
            if (nab || (c.kind != 1 && nd[3])) {
                sprintf(fmt, "FFMA%s%s @0, %s$1, $2, %s$3", ftz ? ".FTZ" : "", has(&o, "rz") ? ".RZ" : has(&o, "rm") ? ".RM" : has(&o, "rp") ? ".RP" : "",
                        nab ? "-" : "", c.kind != 1 && nd[3] ? "-" : "");
            }
            E(s, fmt, 4, V(s, st, 0), nd[ka] ? VR(s, nd[ka], 1, PX_R_F32) : VR(s, st, ka, PX_R_F32), b, c);
        }
        return;
    }
    if (na == 3 && (!strcmp(op, "min") || !strcmp(op, "max")) && !strcmp(t, "f32")) {
        /* (.NaN: a NaN operand gives NaN; .xorsign.abs: the larger or smaller magnitude, with the sign the two
           signs give together. Any other modifier is refused: taken for the plain one, max.NaN.xorsign.abs
           gave ufsm's f4ws weight gradients wrong.) */
        int nan = 0, xs = 0, k2, other = 0;
        for (k2 = 1; k2 + 1 < o.n; k2++)
            if (!strcmp(o.w[k2], "NaN"))
                nan = 1;
            else if (!strcmp(o.w[k2], "xorsign") && k2 + 2 < o.n && !strcmp(o.w[k2 + 1], "abs"))
                xs = 1, k2++;
            else if (strcmp(o.w[k2], "ftz"))
                other = 1;
        if (other || (ftz && (nan || xs))) {
            fail(s, "a min / max with modifiers not selected yet", st);
            return;
        }
        sprintf(fmt, "FMNMX%s%s%s @0, %s, %s, %s", ftz ? ".FTZ" : "", nan ? ".NAN" : "", xs ? ".XORSIGN" : "", xs ? "|$1|" : "$1", xs ? "|$2|" : "$2", op[1] == 'i' ? "PT" : "!PT");
        {   /* (each operand made in turn: the order of a call's arguments is the host compiler's) */
            struct val a1 = VR(s, st, 1, PX_R_F32), a2 = VR(s, st, 2, PX_R_F32);
            E(s, fmt, 3, V(s, st, 0), a1, a2);
        }
        return;
    }
    if (na == 3 && (!strcmp(op, "min") || !strcmp(op, "max")) && (!strcmp(t, "s32") || !strcmp(t, "u32"))) {
        sprintf(fmt, "VIMNMX.%s @0, $1, $2, %s", t[0] == 'u' ? "U32" : "S32", op[1] == 'i' ? "PT" : "!PT");
        E(s, fmt, 3, V(s, st, 0), VR(s, st, 1, PX_R_B32), V(s, st, 2));
        return;
    }
    if (na == 3 && (!strcmp(op, "min") || !strcmp(op, "max")) && (!strcmp(t, "s64") || !strcmp(t, "u64"))) {
        /* (a compare and a choice; ptxas has one instruction for it that our tables do not know yet) */
        struct val p = R(newv(s, PX_R_PRED)), a = VR(s, st, 1, PX_R_B64), b = VR(s, st, 2, PX_R_B64);
        sprintf(fmt, "ISETP.%s.%s.AND @0, PT, $1, $2, PT", op[1] == 'i' ? "LT" : "GT", t[0] == 'u' ? "U64" : "S64");
        E(s, fmt, 3, p, a, b);
        E(s, "SEL.64 @0, $1, $2, $3", 4, V(s, st, 0), a, b, p);
        return;
    }
    /* a / b by the reciprocal with small results flushed to zero: no scaling (as ptxas has it); a divisor that
       is written out is turned over here */
    if (na == 3 && !strcmp(st->name, "div.approx.ftz.f32")) {
        const struct px_opnd *bo = arg(s, st, 2);
        if (bo && bo->kind == PX_O_FIMM && bo->w == 4) {
            union { float f; unsigned u; } c;
            struct val k;
            c.u = (unsigned)bo->v;
            c.f = 1.0f / c.f;
            k = I((px_u64)c.u);
            E(s, "FMUL.FTZ @0, $1, $2", 3, V(s, st, 0), VR(s, st, 1, PX_R_B32), k);
        } else if (f32_one(s, st, 1) && !getenv("PX_NORCP1")) {
            /* (1 / b: the reciprocal alone, as ptxas has it - it was multiplied by 1 after, an FMUL for each
               SiLU of the GN+SiLU staging of nwc's bf16 dconv, 76 in the loop of the 48x48 one. PX_NORCP1) */
            E(s, "MUFU.RCP @0, $1", 2, V(s, st, 0), VR(s, st, 2, PX_R_B32));
        } else {
            struct val tt = R(newv(s, PX_R_B32));
            E(s, "MUFU.RCP @0, $1", 2, tt, VR(s, st, 2, PX_R_B32));
            E(s, "FMUL.FTZ @0, $1, $2", 3, V(s, st, 0), tt, VR(s, st, 1, PX_R_B32));
        }
        return;
    }
    if (na == 3 && !strcmp(op, "setp") && o.n == 3 && (!strcmp(t, "s32") || !strcmp(t, "u32") || !strcmp(t, "b32"))) {
        static const char *const cc[][3] = {{"eq", "EQ", "EQ"}, {"ne", "NE", "NE"}, {"lt", "LT", "LT.U32"}, {"le", "LE", "LE.U32"},
                                            {"gt", "GT", "GT.U32"}, {"ge", "GE", "GE.U32"}, {"lo", "LT.U32", "LT.U32"},
                                            {"ls", "LE.U32", "LE.U32"}, {"hi", "GT.U32", "GT.U32"}, {"hs", "GE.U32", "GE.U32"}, {0, 0, 0}};
        int k;
        /* (a predicate turned into 1 or 0 and tested again - "selp.b32 r, 1, 0, q; ...; setp.ne p, r, 0", as mcc
           writes a C condition kept in an int: p is q, or its opposite for eq; a copy for SEL and ISETP, whose
           latencies stood in a row: 30 such in papyrus' mxf4 dconv. PX_NOSELSETP) */
        if ((!strcmp(o.w[1], "ne") || !strcmp(o.w[1], "eq")) && isimm(s, st, 2) && !V(s, st, 2).imm && arg(s, st, 1) &&
            arg(s, st, 1)->kind == PX_O_REG && !getenv("PX_NOSELSETP")) {
            const struct px_stmt *d = line_def(s->f, st, arg(s, st, 1)->reg);
            const struct px_opnd *q0 = d ? &s->f->op[d->op0] : 0;
            if (d && !d->guard && !strcmp(d->name, "selp.b32") && d->nop == 4 && q0[1].kind == PX_O_IMM && q0[1].v == 1 && q0[2].kind == PX_O_IMM &&
                q0[2].v == 0 && q0[3].kind == PX_O_REG && q0[3].reg2 < 0 && line_def(s->f, st, q0[3].reg) == line_def(s->f, d, q0[3].reg)) {
                if (strcmp(o.w[1], "ne") || V(s, st, 0).v != V(s, d, 3).v || st->guard)
                    E(s, !strcmp(o.w[1], "ne") ? "PLOP3.LUT @0, PT, $1, PT, PT, 0x80, 0x8" : "PLOP3.LUT @0, PT, $1, PT, PT, 0x8, 0x80", 2, V(s, st, 0),
                      V(s, d, 3));
                return;
            }
        }
        for (k = 0; cc[k][0]; k++)
            if (!strcmp(o.w[1], cc[k][0])) {
                sprintf(fmt, "ISETP.%s.AND @0, PT, $1, $2, PT", cc[k][t[0] == 'u' ? 2 : 1]);
                E(s, fmt, 3, V(s, st, 0), VR(s, st, 1, PX_R_B32), V(s, st, 2));
                return;
            }
    }
    if (na == 4 && !strcmp(op, "selp") && (!strcmp(t, "b32") || !strcmp(t, "u32") || !strcmp(t, "s32") || !strcmp(t, "f32"))) {
        if (isimm(s, st, 1) && V(s, st, 1).imm && (!isimm(s, st, 2) || !V(s, st, 2).imm) && !getenv("PX_NOFIMM")) {
            /* (a constant chosen when the predicate holds: the other way round on the predicate's opposite,
               zero for the other being the zero register) */
            sprintf(fmt, "%s @0, %s, $2, !$3", !strcmp(t, "f32") ? "FSEL" : "SEL", isimm(s, st, 2) ? "RZ" : "$1");
            E(s, fmt, 4, V(s, st, 0), V(s, st, 2), V(s, st, 1), V(s, st, 3));
            return;
        }
        /* "neg.f32 n, x; selp.f32 d, n, e, p" (or e, n) in one straight line, x not written in between: "FSEL d, -x, e, p",
           as ptxas has it - the negation an operand's, and the FADD gone when nothing else reads n (recon's FFT
           columns: 16 such). PX_NOFSELNEG: the FADD and FSEL */
        if (!strcmp(t, "f32") && !px_isel_safe && !getenv("PX_NOFSELNEG")) {
            int k;
            for (k = 1; k <= 2; k++) {
                const struct px_opnd *a = &s->f->op[st->op0 + k], *x;
                const struct px_stmt *d;
                if (a->kind != PX_O_REG || a->reg2 >= 0 || !(d = line_def(s->f, st, a->reg)) || strcmp(d->name, "neg.f32") || d->nop != 2)
                    continue;
                x = &s->f->op[d->op0 + 1];
                if (x->kind != PX_O_REG || x->reg2 >= 0 || x->reg == a->reg || line_def(s->f, st, x->reg) != line_def(s->f, d, x->reg))
                    continue;
                E(s, k == 1 ? "FSEL @0, -$1, $2, $3" : "FSEL @0, $2, -$1, $3", 4, V(s, st, 0), VR(s, d, 1, PX_R_F32), V(s, st, 3 - k), V(s, st, 3));
                return;
            }
        }
        sprintf(fmt, "%s @0, $1, $2, $3", !strcmp(t, "f32") ? "FSEL" : "SEL");
        E(s, fmt, 4, V(s, st, 0), VR(s, st, 1, PX_R_B32), V(s, st, 2), V(s, st, 3));
        return;
    }
    if (na == 2 && !strcmp(op, "cvt") && o.n == 3) {
        const char *to = o.w[1], *from = o.w[2];
        if (!strcmp(to, "s64") && !strcmp(from, "s32")) {
            E(s, "MOV @0, $1", 2, V(s, st, 0), V(s, st, 1));
            E(s, "SHF.R.S32.HI @0h, RZ, 0x1f, $1", 2, V(s, st, 0), V(s, st, 1));
            return;
        }
        if ((!strcmp(to, "u64") || !strcmp(to, "s64")) && !strcmp(from, "u32")) {
            E(s, "MOV ^0, $1", 2, V(s, st, 0), V(s, st, 1));
            E(s, "MOV @0h, RZ", 1, V(s, st, 0));
            return;
        }
        if ((!strcmp(to, "u32") || !strcmp(to, "s32")) && is64(from)) {
            E(s, "MOV @0, $1", 2, V(s, st, 0), V(s, st, 1)); /* (the lower half of the 64-bit register) */
            return;
        }
    }
    if (na == 2 && !strcmp(op, "abs") && !strcmp(t, "s32")) {
        E(s, "IABS @0, $1", 2, V(s, st, 0), VR(s, st, 1, PX_R_B32));
        return;
    }
    if (na == 2 && !strcmp(op, "abs") && !strcmp(t, "f32")) {
        sprintf(fmt, "FADD%s @0, -RZ, |$1|", ftz ? ".FTZ" : "");
        E(s, fmt, 2, V(s, st, 0), VR(s, st, 1, PX_R_F32));
        return;
    }
    if (na == 2 && !strcmp(op, "neg") && !strcmp(t, "f32")) {
        E(s, "FADD @0, -RZ, -$1", 2, V(s, st, 0), VR(s, st, 1, PX_R_F32));
        return;
    }
    if (na == 2 && !strcmp(op, "neg") && (!strcmp(t, "s32") || !strcmp(t, "u32"))) {
        E(s, "IADD @0, RZ, -$1", 2, V(s, st, 0), VR(s, st, 1, PX_R_B32));
        return;
    }
    /* with small results flushed to zero these are one instruction (without: ptxas scales small arguments first) */
    if (na == 2 && has(&o, "approx") && has(&o, "ftz") && !strcmp(t, "f32") &&
        (!strcmp(op, "sqrt") || !strcmp(op, "lg2") || !strcmp(op, "rcp") || !strcmp(op, "rsqrt"))) {
        sprintf(fmt, "MUFU.%s @0, $1", !strcmp(op, "sqrt") ? "SQRT" : !strcmp(op, "lg2") ? "LG2" : !strcmp(op, "rcp") ? "RCP" : "RSQ");
        E(s, fmt, 2, V(s, st, 0), VR(s, st, 1, PX_R_F32));
        return;
    }
    if (na == 2 && has(&o, "approx") && has(&o, "ftz") && !strcmp(t, "f32") && (!strcmp(op, "sin") || !strcmp(op, "cos"))) {
        /* (the argument in turns: times 1 / 2 pi, rounded toward zero) */
        struct val tt = R(newv(s, PX_R_B32));
        E(s, "FMUL.RZ @0, $1, 0x3e22f983", 2, tt, VR(s, st, 1, PX_R_F32));
        E(s, op[0] == 's' ? "MUFU.SIN @0, $1" : "MUFU.COS @0, $1", 2, V(s, st, 0), tt);
        return;
    }
    if (na == 2 && (!strcmp(op, "tanh") || !strcmp(op, "ex2")) && !strcmp(t, "f32") && has(&o, "approx")) {
        sprintf(fmt, "MUFU.%s @0, $1", op[0] == 't' ? "TANH" : "EX2");
        E(s, fmt, 2, V(s, st, 0), VR(s, st, 1, PX_R_F32));
        return;
    }
    if (na == 3 && !strcmp(op, "mul") && has(&o, "hi") && (!strcmp(t, "s32") || !strcmp(t, "u32"))) {
        sprintf(fmt, "IMAD.HI%s @0, $1, $2, RZ", t[0] == 'u' ? ".U32" : "");
        E(s, fmt, 3, V(s, st, 0), VR(s, st, 1, PX_R_B32), V(s, st, 2));
        return;
    }
    /* (a 64-bit product with a number of 31 bits: its upper half is nothing, two instructions and no register
       for the number. PX_NOSXMUL) */
    if (na == 3 && !strcmp(op, "mul") && has(&o, "lo") && is64(t) && isimm(s, st, 2) && !isimm(s, st, 1) && !getenv("PX_NOSXMUL") &&
        V(s, st, 2).imm < 0x7fffffffUL) {
        unsigned long k = (unsigned long)V(s, st, 2).imm;
        struct val a = VR(s, st, 1, PX_R_B64), tmp = R(newv(s, PX_R_B64));
        if (a.kind == 0) {
            sprintf(fmt, "IMAD.WIDE.U32 @0, $1, 0x%lx, RZ", k);
            E(s, fmt, 2, tmp, a);
            sprintf(fmt, "IMAD @0h, $1h, 0x%lx, $0h", k);
            E(s, fmt, 2, tmp, a);
            E(s, "MOV.64 @0, $1", 2, V(s, st, 0), tmp);
            return;
        }
    }
    if (na == 3 && !strcmp(op, "mul") && has(&o, "lo") && is64(t)) {
        /* (a 64-bit product from three 32-bit ones) */
        struct val a = VR(s, st, 1, PX_R_B64), b = VR(s, st, 2, PX_R_B64), tmp = R(newv(s, PX_R_B64));
        if (a.kind != 0 || b.kind != 0) {
            fail(s, "a 64-bit product with a zero: not selected yet", st);
            return;
        }
        /* (of two 32-bit values extended the same way - every write of either register is cvt.s64.s32, or
           every one cvt.u64.u32: the product of their lower halves, one instruction for three. PX_NOSXMUL) */
        if (sx_kind(s, st, 1) && sx_kind(s, st, 1) == sx_kind(s, st, 2)) {
            E(s, sx_kind(s, st, 1) == 1 ? "IMAD.WIDE @0, $1, $2, RZ" : "IMAD.WIDE.U32 @0, $1, $2, RZ", 3, V(s, st, 0), a, b);
            return;
        }
        /* (one of them a cvt.s64.s32 of a 32-bit x made earlier in the straight line: x and its sign read where they
           are, "IMAD.WIDE.U32 t, a, x; IMAD t.h, a.h, x, t.h; IMAD t.h, a, sign(x), t.h", and the conversion goes
           when nothing else reads it. Each conversion of the same x was a pair of its own, two MOVs: 218 in a
           winograd kernel of winding's (q0f849c048ebd6321), whose sizes come so. PX_NOSXSRC) */
        {
            int side, x = -1;
            for (side = 2; side >= 1 && x < 0; side--)
                x = sx_src(s, st, side);
            side++;
            if (x >= 0) {
                struct val o64 = side == 2 ? a : b, xv = R(s->rb + x), sg = R(newv(s, PX_R_B32));
                E(s, "SHF.R.S32.HI @0, RZ, 0x1f, $1", 2, sg, xv);
                E(s, "IMAD.WIDE.U32 @0, $1, $2, RZ", 3, tmp, o64, xv);
                E(s, "IMAD @0h, $1h, $2, $0h", 3, tmp, o64, xv);
                E(s, "IMAD @0h, $1, $2, $0h", 3, tmp, o64, sg);
                E(s, "MOV.64 @0, $1", 2, V(s, st, 0), tmp);
                return;
            }
        }
        /* (one of them a cvt.u64.u32 of x so: "IMAD.WIDE.U32 t, a, x; IMAD t.h, a.h, x, t.h", the upper half of the
           conversion nothing - recon's FFT columns, an index times the row's stride: "MOV x.h, RZ" and an IMAD
           by it each) */
        {
            int side, x = -1;
            for (side = 2; side >= 1 && x < 0; side--)
                x = zx_src(s, st, side);
            side++;
            if (x >= 0) {
                struct val o64 = side == 2 ? a : b, xv = R(s->rb + x);
                E(s, "IMAD.WIDE.U32 @0, $1, $2, RZ", 3, tmp, o64, xv);
                E(s, "IMAD @0h, $1h, $2, $0h", 3, tmp, o64, xv);
                E(s, "MOV.64 @0, $1", 2, V(s, st, 0), tmp);
                return;
            }
        }
        E(s, "IMAD.WIDE.U32 @0, $1, $2, RZ", 3, tmp, a, b);
        E(s, "IMAD @0h, $1h, $2, $0h", 3, tmp, a, b);
        E(s, "IMAD @0h, $1, $2h, $0h", 3, tmp, a, b);
        E(s, "MOV.64 @0, $1", 2, V(s, st, 0), tmp);
        return;
    }
    if (na == 3 && !strcmp(st->name, "shl.b64") && arg(s, st, 0) && arg(s, st, 0)->kind == PX_O_REG) {
        /* (the sum that alone reads it makes it itself: see add) */
        const struct px_stmt *q;
        int dr = arg(s, st, 0)->reg, j, n = 0, hit = 0;
        for (q = st + 1; q < s->f->st + s->f->nst && q->kind == PX_S_INSN && n < 48 && !hit; q++, n++)
            for (j = q->op0; j < q->op0 + q->nop; j++)
                if ((s->f->op[j].kind == PX_O_REG || s->f->op[j].kind == PX_O_MEM) && s->f->op[j].reg == dr) {
                    hit = 1;
                    if ((q->nop == 3 && j == q->op0 + 1 && lea64_shift(s, q, 1) == st) || (q->nop == 3 && j == q->op0 + 2 && lea64_shift(s, q, 2) == st))
                        return;
                    break;
                }
    }
    /* (an arithmetic shift right by a number is shr.s64's own, below: two funnel shifts by the number, where this
       one put the number into a register first) */
    if (na == 3 && (!strcmp(op, "shr") || !strcmp(op, "shl")) && is64(t) &&
        !(!strcmp(st->name, "shr.s64") && isimm(s, st, 2) && (unsigned long)V(s, st, 2).imm <= 63 && !getenv("PX_NOSHRSI"))) {
        struct val d = V(s, st, 0), a = VR(s, st, 1, PX_R_B64), tmp = R(newv(s, PX_R_B64));
        int imm = isimm(s, st, 2);
        unsigned long k = imm ? (unsigned long)V(s, st, 2).imm : 0;
        if (a.kind != 0) {
            fail(s, "a 64-bit shift of a constant: not selected yet", st);
            return;
        }
        if (!imm || k > 63 || (op[2] == 'r' && t[0] == 's')) {
            /* by a register, or arithmetic: the pair of funnel shifts takes any count (64 and more shift all out) */
            struct val c = VR(s, st, 2, PX_R_B32);
            if (op[2] == 'r' && t[0] == 's') {
                E(s, "SHF.R.S64 @0, $1, $2, $1h", 3, tmp, a, c);
                E(s, "SHF.R.S32.HI @0h, RZ, $2, $1h", 3, tmp, a, c);
            } else if (op[2] == 'r') {
                E(s, "SHF.R.U64 @0, $1, $2, $1h", 3, tmp, a, c);
                E(s, "SHF.R.U32.HI @0h, RZ, $2, $1h", 3, tmp, a, c);
            } else {
                /* (the lower half first: a write of it begins the pair) */
                E(s, "SHF.L.U32 ^0, $1, $2, RZ", 3, tmp, a, c);
                E(s, "SHF.L.U64.HI @0h, $1, $2, $1h", 3, tmp, a, c);
            }
            E(s, "MOV.64 @0, $1", 2, d, tmp);
            return;
        }
        if (op[2] == 'r') {
            if (k < 32) {
                E(s, "SHF.R.U64 @0, $1, $2, $1h", 3, tmp, a, I(k));
                E(s, "SHF.R.U32.HI @0h, RZ, $2, $1h", 3, tmp, a, I(k));
            } else {
                E(s, "SHF.R.U32.HI @0, RZ, $2, $1h", 3, tmp, a, I(k - 32));
                E(s, "MOV @0h, RZ", 1, tmp);
            }
        } else {
            if (k < 32) {
                E(s, "SHF.L.U32 ^0, $1, $2, RZ", 3, tmp, a, I(k));
                E(s, "SHF.L.U64.HI @0h, $1, $2, $1h", 3, tmp, a, I(k));
            } else {
                E(s, "SHF.L.U32 @0h, $1, $2, RZ", 3, tmp, a, I(k - 32));
                E(s, "MOV @0, RZ", 1, tmp);
            }
        }
        E(s, "MOV.64 @0, $1", 2, d, tmp);
        return;
    }
    if (na == 3 && !strcmp(op, "setp") && o.n == 3 && (!strcmp(t, "s64") || !strcmp(t, "u64") || !strcmp(t, "b64"))) {
        static const char *const cc[][2] = {{"eq", "EQ"}, {"ne", "NE"}, {"lt", "LT"}, {"le", "LE"}, {"gt", "GT"}, {"ge", "GE"}, {0, 0}};
        struct val b = V(s, st, 2);
        int k;
        /* (a number below 2^31 stands in the comparison, as ptxas has it - "ISETP.LT.S64.AND P0, PT, R10, 0x40, PT":
           the number in two registers was two MOVs in each turn of nwc's staging loops. PX_NOS64I) */
        if (b.kind == 1 && b.imm > 0 && b.imm < 0x80000000L && !getenv("PX_NOS64I"))
            ;
        else if (b.kind == 1 && b.imm != 0)
            b = VR(s, st, 2, PX_R_B64);
        else if (b.kind == 1)
            b.kind = 2;
        for (k = 0; cc[k][0]; k++)
            if (!strcmp(o.w[1], cc[k][0])) {
                sprintf(fmt, "ISETP.%s.%s.AND @0, PT, $1, $2, PT", cc[k][1], t[0] == 'u' ? "U64" : "S64");
                E(s, fmt, 3, V(s, st, 0), VR(s, st, 1, PX_R_B64), b);
                return;
            }
    }
    if (na == 3 && !strcmp(op, "setp") && !strcmp(t, "f32")) {
        char cc[16];
        size_t k;
        for (k = 0; o.w[1][k] && k < sizeof cc - 1; k++)
            cc[k] = (char)(o.w[1][k] - 'a' + 'A');
        cc[k] = 0;
        sprintf(fmt, "FSETP.%s%s.AND @0, PT, $1, $2, PT", cc, ftz ? ".FTZ" : "");
        {   /* (each operand made in turn: the order of a call's arguments is the host compiler's) */
            struct val a1 = VR(s, st, 1, PX_R_F32);
            struct val a2 = !getenv("PX_NOFIMM") && isimm(s, st, 2) && V(s, st, 2).imm ? V(s, st, 2) : VR(s, st, 2, PX_R_F32);
            E(s, fmt, 3, V(s, st, 0), a1, a2);
        }
        return;
    }
    if (na == 4 && !strcmp(op, "selp") && is64(t) && strcmp(t, "f64")) {
        struct val a1 = VR(s, st, 1, PX_R_B64), a2 = VR(s, st, 2, PX_R_B64);   /* (in turn: a call's arguments are in the host compiler's order) */
        E(s, "SEL.64 @0, $1, $2, $3", 4, V(s, st, 0), a1, a2, V(s, st, 3));
        return;
    }
    if (na == 3 && (!strcmp(op, "and") || !strcmp(op, "or")) && !strcmp(t, "pred")) {
        sprintf(fmt, "PLOP3.LUT @0, PT, $1, $2, PT, %s", op[0] == 'a' ? "0x80, 0x8" : "0xf8, 0x8f");
        E(s, fmt, 3, V(s, st, 0), V(s, st, 1), V(s, st, 2));
        return;
    }
    if (na == 2 && !strcmp(op, "cvt") && o.n == 3) {
        const char *to = o.w[1], *from = o.w[2];
        int tn = !strcmp(to, "u16") || !strcmp(to, "s16") || !strcmp(to, "u8") || !strcmp(to, "s8") || !strcmp(to, "u32") || !strcmp(to, "s32");
        if (!strcmp(to, "f32") && !strcmp(from, "f16")) {
            E(s, "HADD2.F32 @0, -RZ, $1.H0_H0", 2, V(s, st, 0), V(s, st, 1));
            return;
        }
        if ((!strcmp(to, "u32") || !strcmp(to, "s32")) && (!strcmp(from, "u16") || !strcmp(from, "u8") || !strcmp(from, "s16"))) {
            sprintf(fmt, "PRMT @0, $1, %s, RZ", !strcmp(from, "u16") ? "0x7710" : !strcmp(from, "u8") ? "0x7770" : "0x9910");
            E(s, fmt, 2, V(s, st, 0), V(s, st, 1));
            return;
        }
        if (tn && (!strcmp(from, "u32") || !strcmp(from, "s32")) && strcmp(to, "u32") && strcmp(to, "s32")) {
            E(s, "MOV @0, $1", 2, V(s, st, 0), V(s, st, 1)); /* (a narrower register holds the whole word: who reads it widens) */
            return;
        }
    }
    if (na == 2 && !strcmp(op, "cvt") && !strcmp(st->name, "cvt.rzi.ftz.u32.f32")) {
        E(s, "F2I.FTZ.U32.TRUNC.NTZ @0, $1", 2, V(s, st, 0), VR(s, st, 1, PX_R_F32));
        return;
    }
    if (na == 2 && !strcmp(st->name, "cvt.rn.f32.u32")) {
        E(s, "I2FP.F32.U32 @0, $1", 2, V(s, st, 0), VR(s, st, 1, PX_R_B32));
        return;
    }
    if (na == 2 && !strcmp(st->name, "cvt.rmi.f32.f32")) {
        E(s, "FRND.FLOOR @0, $1", 2, V(s, st, 0), VR(s, st, 1, PX_R_F32));
        return;
    }
    if (na == 2 && !strcmp(st->name, "cvt.rn.f16x2.e4m3x2")) {
        E(s, "F2FP.F16.E4M3.UNPACK_B @0, $1", 2, V(s, st, 0), V(s, st, 1));
        return;
    }
    if (na == 4 && !strcmp(st->name, "fma.rn.f16x2")) {
        struct val a1 = VR(s, st, 1, PX_R_B32), a2 = VR(s, st, 2, PX_R_B32), a3 = VR(s, st, 3, PX_R_B32);   /* (in turn) */
        E(s, "HFMA2 @0, $1, $2, $3", 4, V(s, st, 0), a1, a2, a3);
        return;
    }
    /* an address in local memory to a generic one and back: the window's base is c[0x0][0x2f8] (64 bits) */
    if (na == 2 && (!strcmp(st->name, "cvta.local.u64") || !strcmp(st->name, "cvta.to.local.u64"))) {
        struct val b = R(newv(s, PX_R_B64));
        E(s, SASS_SM8X ? "LDC.64 @0, c[0x0][0x20]" : "LDC.64 @0, c[0x0][0x2f8]", 1, b);
        E(s, st->name[5] == 'l' ? "IADD.64 @0, $1, $2" : "IADD.64 @0, $1, -$2", 3, V(s, st, 0), VR(s, st, 1, PX_R_B64), b);
        return;
    }
    /* a shared address made generic: the upper half is the window's */
    /* a generic address as a shared one: its lower 32 bits; as a global one: itself */
    if (na == 2 && !strcmp(st->name, "cvta.to.shared.u64")) {
        struct val tt = R(newv(s, PX_R_B32)), d = V(s, st, 0);
        if (SASS_SM8X) {
            /* (sm_8x: the window's base taken off) */
            struct val b = R(newv(s, PX_R_B32));
            E(s, "LDC @0, c[0x0][0x18]", 1, b);
            E(s, "IADD @0, $1, -$2", 3, tt, VR(s, st, 1, PX_R_B64), b);
        } else
        E(s, "MOV @0, $1", 2, tt, VR(s, st, 1, PX_R_B64));
        E(s, "MOV ^0, $1", 2, d, tt);
        E(s, "MOV @0h, RZ", 1, d);
        return;
    }
    if (na == 2 && (!strcmp(st->name, "cvta.to.global.u64") || !strcmp(st->name, "cvta.global.u64"))) {
        E(s, "MOV.64 @0, $1", 2, V(s, st, 0), VR(s, st, 1, PX_R_B64));
        return;
    }
    if (na == 2 && !strcmp(st->name, "cvta.shared.u64") && SASS_SM8X) {
        /* (sm_8x: the window's 64-bit base added) */
        struct val b = R(newv(s, PX_R_B64)), a = VR(s, st, 1, PX_R_B64), z = R(newv(s, PX_R_B64));
        E(s, "LDC.64 @0, c[0x0][0x18]", 1, b);
        E(s, "MOV ^0, $1", 2, z, a);
        E(s, "MOV @0h, RZ", 1, z);
        E(s, "IADD.64 @0, $1, $2", 3, V(s, st, 0), z, b);
        return;
    }
    if (na == 2 && !strcmp(st->name, "cvta.shared.u64")) {
        struct val hi = R(newv(s, PX_R_B32)), a = VR(s, st, 1, PX_R_B64);
        E(s, "S2R @0, SR_SWINHI", 1, hi);
        E(s, "MOV ^0, $1", 2, V(s, st, 0), a);
        E(s, "MOV @0h, $1", 2, V(s, st, 0), hi);
        return;
    }
    if ((!strcmp(op, "ld") || !strcmp(op, "st")) && has(&o, "local") && o.n == 3) {
        int ld = op[0] == 'l';
        const struct px_opnd *a = arg(s, st, ld ? 1 : 0);
        struct val x = ld ? V(s, st, 0) : VR(s, st, 1, is64(t) ? PX_R_B64 : PX_R_B32);
        char offs[40];
        if (!a || a->kind != PX_O_MEM || a->reg < 0) {
            fail(s, "a local address that is not a register: not selected yet", st);
            return;
        }
        offs[0] = 0;
        if (a->off)
            sprintf(offs, a->off < 0 ? "-0x%lx" : "+0x%lx", a->off < 0 ? -a->off : a->off);
        if (ld)
            sprintf(fmt, "LDL%s @0, [$1%s]", sfx_ld(t), offs);
        else
            sprintf(fmt, "STL%s [$1%s], $0", sfx_ld(t), offs);
        E(s, fmt, 2, x, R(s->rb + a->reg));
        return;
    }
    if ((!strcmp(op, "ld") || !strcmp(op, "st")) && has(&o, "shared") && o.n == 3) {
        int ld = op[0] == 'l';
        const struct px_opnd *a = arg(s, st, ld ? 1 : 0);
        struct val x = ld ? V(s, st, 0) : VR(s, st, 1, is64(t) ? PX_R_B64 : PX_R_B32);
        char offs[40];
        if (!a || a->kind != PX_O_MEM || a->reg < 0) {
            fail(s, "a shared address that is not a register: not selected yet", st);
            return;
        }
        offs[0] = 0;
        if (a->off)
            sprintf(offs, a->off < 0 ? "-0x%lx" : "+0x%lx", a->off < 0 ? -a->off : a->off);
        if (ld)
            sprintf(fmt, "LDS%s @0, [$1%s]", sfx_ld(t), offs);
        else
            sprintf(fmt, "STS%s [$1%s], $0", sfx_ld(t), offs);
        E(s, fmt, 2, x, R(s->rb + a->reg));
        return;
    }
    /* 32-bit division and remainder. By 0 the result is ~0 (what ptxas's code gives; PTX leaves it open). */
    if (na == 3 && (!strcmp(op, "div") || !strcmp(op, "rem")) && (!strcmp(t, "u32") || !strcmp(t, "s32")) && o.n == 2) {
        struct val a = VR(s, st, 1, PX_R_B32), b = VR(s, st, 2, PX_R_B32), q, r, x, pz = R(newv(s, PX_R_PRED)), nb = R(newv(s, PX_R_B32));
        int sg = t[0] == 's', dv = op[0] == 'd';
        if (a.kind != 0 || b.kind != 0) {
            a = R(newv(s, PX_R_B32));
            b = R(newv(s, PX_R_B32));
            E(s, "MOV @0, $1", 2, a, V(s, st, 1));
            E(s, "MOV @0, $1", 2, b, V(s, st, 2));
        }
        if (sg) {
            struct val aa = R(newv(s, PX_R_B32)), ab = R(newv(s, PX_R_B32)), pn = R(newv(s, PX_R_PRED)), n = R(newv(s, PX_R_B32));
            E(s, "IABS @0, $1", 2, aa, a);
            E(s, "IABS @0, $1", 2, ab, b);
            udiv32(s, aa, ab, &q, &r);
            x = dv ? q : r;
            if (dv) {
                struct val sx = R(newv(s, PX_R_B32));
                E(s, "LOP3.LUT @0, $1, $2, RZ, 0x3c, !PT", 3, sx, a, b);
                E(s, "ISETP.LT.AND @0, PT, $1, RZ, PT", 2, pn, sx);
            } else
                E(s, "ISETP.LT.AND @0, PT, $1, RZ, PT", 2, pn, a);
            {
                struct val n0 = R(newv(s, PX_R_B32));
                E(s, "IADD @0, RZ, -$1", 2, n0, x);
                E(s, "SEL @0, $1, $2, $3", 4, n, n0, x, pn);
            }
            x = n;
        } else {
            udiv32(s, a, b, &q, &r);
            x = dv ? q : r;
        }
        E(s, "ISETP.EQ.U32.AND @0, PT, $1, RZ, PT", 2, pz, b);
        E(s, "LOP3.LUT @0, RZ, $1, RZ, 0x33, !PT", 2, nb, b);
        E(s, "SEL @0, $1, $2, $3", 4, V(s, st, 0), nb, x, pz);
        return;
    }
    /* 64-bit division and remainder, unsigned and signed: the same method with 64-bit steps (the reciprocal
       from a float is good to 24 bits, two steps make it exact enough for two corrections) */
    if (na == 3 && (!strcmp(op, "div") || !strcmp(op, "rem")) && (!strcmp(t, "u64") || !strcmp(t, "s64")) && o.n == 2) {
        struct val a0 = VR(s, st, 1, PX_R_B64), b0 = VR(s, st, 2, PX_R_B64), a = R(newv(s, PX_R_B64)), b = R(newv(s, PX_R_B64));
        struct val f = R(newv(s, PX_R_B32)), r = R(newv(s, PX_R_B64)), tt = R(newv(s, PX_R_B64)), q = R(newv(s, PX_R_B64));
        struct val rem = R(newv(s, PX_R_B64)), x = R(newv(s, PX_R_B64)), p = R(newv(s, PX_R_PRED)), one = R(newv(s, PX_R_B64));
        struct val pz = R(newv(s, PX_R_PRED)), nb = R(newv(s, PX_R_B64)), res;
        int sg = t[0] == 's', dv = op[0] == 'd', k;
        if (a0.kind != 0 || b0.kind != 0) {
            fail(s, "a 64-bit division with a zero operand: not selected yet", st);
            return;
        }
        if (sg) {
            /* |a|, |b| */
            E(s, "ISETP.LT.S64.AND @0, PT, $1, RZ, PT", 2, p, a0);
            E(s, "IADD.64 @0, RZ, -$1", 2, a, a0);
            E(s, "SEL.64 @0, $0, $1, $2", 3, a, a0, p);
            E(s, "ISETP.LT.S64.AND @0, PT, $1, RZ, PT", 2, p, b0);
            E(s, "IADD.64 @0, RZ, -$1", 2, b, b0);
            E(s, "SEL.64 @0, $0, $1, $2", 3, b, b0, p);
        } else {
            E(s, "MOV.64 @0, $1", 2, a, a0);
            E(s, "MOV.64 @0, $1", 2, b, b0);
        }
        E(s, "I2F.U64.RP @0, $1", 2, f, b);
        E(s, "MUFU.RCP @0, $0", 1, f);
        E(s, "IADD @0, $0, 0x1ffffffe", 1, f);
        E(s, "F2I.U64.TRUNC @0, $1", 2, r, f);
        for (k = 0; k < 2; k++) {
            mul64lo(s, tt, r, b);
            E(s, "IADD.64 @0, RZ, -$0", 1, tt);
            mulhi64(s, x, r, tt);
            E(s, "IADD.64 @0, $0, $1", 2, r, x);
        }
        mulhi64(s, q, r, a);
        mul64lo(s, tt, q, b);
        E(s, "IADD.64 @0, $1, -$2", 3, rem, a, tt);
        E(s, "MOV ^0, 0x1", 1, one);
        E(s, "MOV @0h, RZ", 1, one);
        for (k = 0; k < 2; k++) {
            E(s, "ISETP.GE.U64.AND @0, PT, $1, $2, PT", 3, p, rem, b);
            E(s, "IADD.64 @0, $1, $2", 3, x, q, one);
            E(s, "SEL.64 @0, $1, $0, $2", 3, q, x, p);
            E(s, "IADD.64 @0, $1, -$2", 3, x, rem, b);
            E(s, "SEL.64 @0, $1, $0, $2", 3, rem, x, p);
        }
        res = dv ? q : rem;
        if (sg) {
            if (dv) {
                E(s, "LOP3.LUT @0, $1h, $2h, RZ, 0x3c, !PT", 3, f, a0, b0);
                E(s, "ISETP.LT.AND @0, PT, $1, RZ, PT", 2, p, f);
            } else
                E(s, "ISETP.LT.S64.AND @0, PT, $1, RZ, PT", 2, p, a0);
            E(s, "IADD.64 @0, RZ, -$1", 2, x, res);
            E(s, "SEL.64 @0, $1, $0, $2", 3, res, x, p);
        }
        /* (by 0: all ones) */
        E(s, "LOP3.LUT @0, $1, $1h, RZ, 0xfc, !PT", 2, f, b0);
        E(s, "ISETP.EQ.U32.AND @0, PT, $1, RZ, PT", 2, pz, f);
        E(s, "MOV ^0, 0xffffffff", 1, nb);
        E(s, "MOV @0h, 0xffffffff", 1, nb);
        E(s, "SEL.64 @0, $1, $2, $3", 4, V(s, st, 0), nb, res, pz);
        return;
    }
    if (na == 3 && !strcmp(op, "mul") && has(&o, "hi") && (!strcmp(t, "u64") || !strcmp(t, "s64"))) {
        struct val a = VR(s, st, 1, PX_R_B64), b = VR(s, st, 2, PX_R_B64), h = R(newv(s, PX_R_B64));
        if (a.kind != 0 || b.kind != 0) {
            fail(s, "the upper half of a product with zero: not selected yet", st);
            return;
        }
        mulhi64(s, h, a, b);
        if (t[0] == 's') {
            /* (signed: less b where a is negative, less a where b is) */
            struct val p = R(newv(s, PX_R_PRED)), x = R(newv(s, PX_R_B64));
            E(s, "ISETP.LT.S64.AND @0, PT, $1, RZ, PT", 2, p, a);
            E(s, "IADD.64 @0, $1, -$2", 3, x, h, b);
            E(s, "SEL.64 @0, $1, $0, $2", 3, h, x, p);
            E(s, "ISETP.LT.S64.AND @0, PT, $1, RZ, PT", 2, p, b);
            E(s, "IADD.64 @0, $1, -$2", 3, x, h, a);
            E(s, "SEL.64 @0, $1, $0, $2", 3, h, x, p);
        }
        E(s, "MOV.64 @0, $1", 2, V(s, st, 0), h);
        return;
    }
    /* A double to a float with what is below the smallest normal float made zero: the conversion, then a
       product with that smallest float where the double was below what rounds up to it (ptxas compares with
       an instruction the tables do not have; this is DSETP with the same constant, true for what is not a
       number so that it stays as the conversion gave it). */
    if (na == 2 && !strcmp(st->name, "cvt.rn.ftz.f32.f64") && !st->guard) {
        struct val a = VR(s, st, 1, PX_R_B64), lim = R(newv(s, PX_R_B64)), p = R(newv(s, PX_R_PRED)), d = R(newv(s, PX_R_B32));
        struct px_minsn *mi;
        E(s, "F2F.F32.F64 @0, $1", 2, d, a);
        E(s, "MOV ^0, 0xf0000000", 1, lim);
        E(s, "MOV @0h, 0x380fffff", 1, lim);
        E(s, "DSETP.GEU.AND @0, PT, |$1|, $2, PT", 3, p, a, lim);
        mi = E(s, "FMUL @0, $0, 0x800000", 1, d);
        mi->guard = p.v;
        mi->gneg = 1;
        E(s, "MOV @0, $1", 2, V(s, st, 0), d);
        return;
    }
    /* The quotient, root and reciprocal: routines of our own, without a branch. An estimate (MUFU), made better
       where it is of a double (each step doubles the bits that are right), then one correction with the
       remainder, which a fused multiply-add gives exactly. The result is within one unit of the last place of
       the true one, not always the nearest: ptxas's is the nearest (its own routine, with a subroutine for the
       hard operands, is not copied here). What the correction cannot do - a zero, an infinity, a NaN, a result
       that is out of range - is seen by the result not being a finite number, and the plain estimate's
       answer is taken, which is right for those. A divisor or radicand too small or too large for the
       estimate is scaled first by a power of two. PX_NORN: refused. */
    if (!st->guard && !getenv("PX_NORN") &&
        ((na == 3 && (!strcmp(st->name, "div.rn.f32") || !strcmp(st->name, "div.f32"))) || (na == 2 && (!strcmp(st->name, "rcp.rn.f32") || !strcmp(st->name, "rcp.f32"))))) {
        /* (of floats: as doubles, whose quotient - right to some 52 bits, where 50 are enough for two operands
           of 24 - becomes the float in one rounding, also where that is below the normal numbers; and no
           operand is too small or too large as a double) */
        int rcp = st->name[0] == 'r', it, fast = !getenv("PX_NOFDIVFAST"), ldone = fast ? s->o->nlab++ : -1;
        struct val a = R(newv(s, PX_R_B64)), b = R(newv(s, PX_R_B64)), r = R(newv(s, PX_R_B64)), one = R(newv(s, PX_R_B64));
        struct val q = R(newv(s, PX_R_B64)), e = R(newv(s, PX_R_B64)), q2 = R(newv(s, PX_R_B64)), q0 = R(newv(s, PX_R_B64)), lim = R(newv(s, PX_R_B64));
        struct val p = R(newv(s, PX_R_PRED));
        struct val fa = R(newv(s, PX_R_B32)), fb = R(newv(s, PX_R_B32)), res = R(newv(s, PX_R_B32));
        if (rcp)
            E(s, "MOV @0, 0x3f800000", 1, fa);
        else
            E(s, "MOV @0, $1", 2, fa, VR(s, st, 1, PX_R_B32));
        E(s, "MOV @0, $1", 2, fb, VR(s, st, rcp ? 1 : 2, PX_R_B32));
        if (fast) {
            /* As ptxas has it: the estimate, one step for it, the quotient and one step for that by the exact
               remainder - seven instructions of floats - and FCHK says for which operands that is not the
               nearest float (ptxas calls a routine then; here the doubles below, which are right for every
               operand and were all there was: 24 instructions, 13 of them of doubles, for each division -
               ufsm's input_rad kernel has seven and took 29.3 ms for ptxas's 5.4). PX_NOFDIVFAST. */
            struct val fr = R(newv(s, PX_R_B32)), fe = R(newv(s, PX_R_B32)), fq = R(newv(s, PX_R_B32)), pf = R(newv(s, PX_R_PRED));
            struct px_minsn *mi;
            E(s, "MUFU.RCP @0, $1", 2, fr, fb);
            E(s, "FCHK @0, $1, $2", 3, pf, fa, fb);
            E(s, "FFMA @0, -$1, $2, 0x3f800000", 3, fe, fb, fr);
            E(s, "FFMA @0, $0, $1, $0", 2, fr, fe);
            E(s, "FFMA @0, $1, $2, RZ", 3, fq, fr, fa);
            E(s, "FFMA @0, -$1, $2, $3", 4, fe, fb, fq, fa);
            E(s, "FFMA @0, $1, $2, $3", 4, res, fr, fe, fq);
            mi = E(s, "BRA", 0), mi->target = ldone, mi->guard = pf.v, mi->gneg = 1;
        }
        E(s, "MOV ^0, 0x0", 1, one);
        E(s, "MOV @0h, 0x3ff00000", 1, one);
        if (rcp)
            E(s, "MOV.64 @0, $1", 2, a, one);
        else
            E(s, "F2F.F64.F32 @0, $1", 2, a, fa);
        E(s, "F2F.F64.F32 @0, $1", 2, b, fb);
        E(s, "MOV ^0, 0x0", 1, r);
        E(s, "MUFU.RCP64H @0h, $1h", 2, r, b);
        E(s, "DMUL @0, $1, $2", 3, q0, a, r);
        for (it = 0; it < 3; it++) {
            E(s, "DFMA @0, -$1, $2, $3", 4, e, b, r, one);
            E(s, "DFMA @0, $0, $1, $0", 2, r, e);
        }
        E(s, "DMUL @0, $1, $2", 3, q, a, r);
        E(s, "DFMA @0, -$1, $2, $3", 4, e, b, q, a);
        E(s, "DFMA @0, $1, $2, $3", 4, q2, e, r, q);
        E(s, "MOV ^0, 0x0", 1, lim);
        E(s, "MOV @0h, 0x7ff00000", 1, lim);
        E(s, "DSETP.LT.AND @0, PT, |$1|, $2, PT", 3, p, q2, lim);
        E(s, "MOV @0h, 0x0", 1, lim);
        E(s, "DSETP.NE.AND @0, PT, $1, $2, $0", 3, p, q2, lim);
        E(s, "SEL ^0, $1, $2, $3", 4, e, q2, q0, p);
        E(s, "SEL @0h, $1h, $2h, $3", 4, e, q2, q0, p);
        /* (a NaN is the one ptxas's routine gives, 0x7fffffff) */
        {
            struct val f = R(newv(s, PX_R_B32));
            E(s, "F2F.F32.F64 @0, $1", 2, f, e);
            E(s, "FSETP.GTU.AND @0, PT, |$1|, 0x7f800000, PT", 2, p, f);
            E(s, "SEL @0, $1, 0x7fffffff, !$2", 3, res, f, p);
        }
        if (fast) {
            struct px_minsn *mi = newi(s);
            mi->label = ldone;
        }
        E(s, "MOV @0, $1", 2, V(s, st, 0), res);
        return;
    }
    if (!st->guard && !getenv("PX_NORN") && na == 2 && (!strcmp(st->name, "sqrt.rn.f32") || !strcmp(st->name, "sqrt.f32"))) {
        struct val a = R(newv(s, PX_R_B32)), y = R(newv(s, PX_R_B32)), r = R(newv(s, PX_R_B32)), e = R(newv(s, PX_R_B32));
        struct val r2 = R(newv(s, PX_R_B32)), fb = R(newv(s, PX_R_B32)), p = R(newv(s, PX_R_PRED));
        struct val sc = R(newv(s, PX_R_B32)), post = R(newv(s, PX_R_B32));
        E(s, "MOV @0, $1", 2, a, VR(s, st, 1, PX_R_B32));
        /* (a below 2^-100, the numbers below the normal ones among them, which the estimate takes for zero:
           times 2^64, and the root times 2^-32) */
        E(s, "MOV @0, 0x3f800000", 1, sc);
        E(s, "MOV @0, 0x3f800000", 1, post);
        E(s, "FSETP.LT.AND @0, PT, |$1|, 0x0d800000, PT", 2, p, a);
        E(s, "SEL @0, $0, 0x5f800000, !$1", 2, sc, p);
        E(s, "SEL @0, $0, 0x2f800000, !$1", 2, post, p);
        E(s, "FMUL @0, $0, $1", 2, a, sc);
        E(s, "MUFU.RSQ @0, $1", 2, y, a);
        E(s, "MUFU.SQRT @0, $1", 2, fb, a);
        E(s, "FMUL @0, $1, $2", 3, r, a, y);
        E(s, "FMUL @0, $0, 0x3f000000", 1, y);
        E(s, "FFMA @0, -$1, $1, $2", 3, e, r, a);
        E(s, "FFMA @0, $1, $2, $3", 4, r2, e, y, r);
        E(s, "FSETP.GEU.AND @0, PT, |$1|, 0x7f800000, PT", 2, p, r2);
        E(s, "SEL @0, $1, $2, $3", 4, r2, fb, r2, p);
        E(s, "FMUL @0, $1, $2", 3, V(s, st, 0), r2, post);
        return;
    }
    if (!st->guard && !getenv("PX_NORN") &&
        ((na == 3 && (!strcmp(st->name, "div.rn.f64") || !strcmp(st->name, "div.f64"))) || (na == 2 && (!strcmp(st->name, "rcp.rn.f64") || !strcmp(st->name, "rcp.f64"))))) {
        /* Of doubles, the nearest one. a and b are each brought between 2^-475 and 2^475 by 2^600 or 2^-600
           (so the quotient that is worked on is between 2^-950 and 2^950), and the quotient is scaled the
           other way after, in one or two steps of 2^600. */
        int rcp = st->name[0] == 'r', it, k2;
        struct val a = R(newv(s, PX_R_B64)), b = R(newv(s, PX_R_B64)), sa = R(newv(s, PX_R_B64)), sb = R(newv(s, PX_R_B64)), r = R(newv(s, PX_R_B64));
        struct val one = R(newv(s, PX_R_B64)), q = R(newv(s, PX_R_B64)), e = R(newv(s, PX_R_B64)), q2 = R(newv(s, PX_R_B64)), q0 = R(newv(s, PX_R_B64));
        struct val lim = R(newv(s, PX_R_B64)), a0 = R(newv(s, PX_R_B64)), b0 = R(newv(s, PX_R_B64)), f = R(newv(s, PX_R_B64)), n = R(newv(s, PX_R_B32));
        struct val p = R(newv(s, PX_R_PRED)), pk = R(newv(s, PX_R_PRED)), ps = R(newv(s, PX_R_PRED)), pn = R(newv(s, PX_R_PRED));
        struct val qs = R(newv(s, PX_R_B64)), rem = R(newv(s, PX_R_B64)), h = R(newv(s, PX_R_B64)), ba = R(newv(s, PX_R_B64)), ra = R(newv(s, PX_R_B64));
        struct val t = R(newv(s, PX_R_B64)), z = R(newv(s, PX_R_B64)), dl = R(newv(s, PX_R_B64)), x = R(newv(s, PX_R_B32)), hx = R(newv(s, PX_R_B32));
        static const char *const lt[2] = {"ISETP.LT.AND @0, PT, $1, RZ, PT", "ISETP.LT.AND @0, PT, $1, 0xc7c00000, PT"};
        static const char *const gt[2] = {"ISETP.GT.AND @0, PT, $1, RZ, PT", "ISETP.GT.AND @0, PT, $1, 0x38400000, PT"};
        E(s, "MOV ^0, 0x0", 1, one);
        E(s, "MOV @0h, 0x3ff00000", 1, one);
        if (rcp)
            E(s, "MOV.64 @0, $1", 2, a0, one);
        else
            E(s, "MOV.64 @0, $1", 2, a0, VR(s, st, 1, PX_R_B64));
        E(s, "MOV.64 @0, $1", 2, b0, VR(s, st, rcp ? 1 : 2, PX_R_B64));
        E(s, "MOV.64 @0, $1", 2, sa, one);
        E(s, "MOV.64 @0, $1", 2, sb, one);
        E(s, "MOV ^0, 0x0", 1, lim);
        E(s, "MOV @0h, 0x22400000", 1, lim);
        E(s, "DSETP.LT.AND @0, PT, |$1|, $2, PT", 3, p, a0, lim);
        E(s, "SEL @0h, $0h, 0x65700000, !$1", 2, sa, p);
        E(s, "DSETP.LT.AND @0, PT, |$1|, $2, PT", 3, p, b0, lim);
        E(s, "SEL @0h, $0h, 0x65700000, !$1", 2, sb, p);
        E(s, "MOV @0h, 0x5da00000", 1, lim);
        E(s, "DSETP.GT.AND @0, PT, |$1|, $2, PT", 3, p, a0, lim);
        E(s, "SEL @0h, $0h, 0x1a700000, !$1", 2, sa, p);
        E(s, "DSETP.GT.AND @0, PT, |$1|, $2, PT", 3, p, b0, lim);
        E(s, "SEL @0h, $0h, 0x1a700000, !$1", 2, sb, p);
        E(s, "DMUL @0, $1, $2", 3, a, a0, sa);
        E(s, "DMUL @0, $1, $2", 3, b, b0, sb);
        /* (n: the steps of 2^600 the quotient is to be scaled by, as their exponent's bits: -2 to 2 steps) */
        E(s, "IADD @0, $1h, -$2h", 3, n, sb, sa);
        E(s, "MOV ^0, 0x0", 1, r);
        E(s, "MUFU.RCP64H @0h, $1h", 2, r, b);
        E(s, "DMUL @0, $1, $2", 3, q0, a, r);
        for (it = 0; it < 4; it++) {
            E(s, "DFMA @0, -$1, $2, $3", 4, e, b, r, one);
            E(s, "DFMA @0, $0, $1, $0", 2, r, e);
        }
        E(s, "DMUL @0, $1, $2", 3, q, a, r);
        E(s, "DFMA @0, -$1, $2, $3", 4, e, b, q, a);
        E(s, "DFMA @0, $1, $2, $3", 4, q2, e, r, q);
        /* (taken if it is a finite number and not a zero; else the plain quotient, which is right for a
           zero, an infinity and a NaN, and has a zero's sign) */
        E(s, "MOV @0h, 0x7ff00000", 1, lim);
        E(s, "DSETP.LT.AND @0, PT, |$1|, $2, PT", 3, pk, q2, lim);
        E(s, "MOV ^0, 0x0", 1, z);
        E(s, "MOV @0h, 0x0", 1, z);
        E(s, "DSETP.NE.AND @0, PT, $1, $2, $0", 3, pk, q2, z);
        E(s, "SEL ^0, $1, $2, $3", 4, e, q2, q0, pk);
        E(s, "SEL @0h, $1h, $2h, $3", 4, e, q2, q0, pk);
        /* (scaled down, where it is to be: what is at 2^-950 or more, so the first step is exact or leaves
           nothing; hx: the exponent's bits to scale back by) */
        E(s, "MOV @0, 0x0", 1, hx);
        for (k2 = 0; k2 < 2; k2++) {
            E(s, lt[k2], 2, p, n);
            E(s, "MOV ^0, 0x0", 1, f);
            E(s, "MOV @0h, 0x3ff00000", 1, f);
            E(s, "SEL @0h, $0h, 0x1a700000, !$1", 2, f, p);
            E(s, "DMUL @0, $0, $1", 2, e, f);
            E(s, "MOV @0, 0x0", 1, x);
            E(s, "SEL @0, $0, 0x25800000, !$1", 2, x, p);
            E(s, "IADD @0, $0, $1", 2, hx, x);
        }
        /* The last place. The quotient so far is the nearest or the one next to it (rounded twice where it was
           scaled down into the numbers below the normal ones). What is left of a after it, a - b q with q
           scaled back, is exact; if that is more than b times half a unit of q's last place, the true
           quotient is nearer to the next number in its direction, which is the one after or before q as bit
           patterns; if it is exactly that much, the even one of the two is taken. */
        /* (q scaled back: exact; in two steps where it went two down) */
        E(s, "MOV ^0, 0x0", 1, f);
        E(s, "IADD @0h, $1, 0x3ff00000", 2, f, hx);
        E(s, "ISETP.GT.AND @0, PT, $1, 0x38400000, PT", 2, p, hx);
        E(s, "SEL @0h, $0h, 0x65700000, !$1", 2, f, p);
        E(s, "DMUL @0, $1, $2", 3, t, e, f);
        E(s, "SEL @0h, $0h, 0x3ff00000, $1", 2, f, p);
        E(s, "DMUL @0, $0, $1", 2, t, f);
        E(s, "MOV.64 @0, $1", 2, qs, t);
        E(s, "DFMA @0, -$1, $2, $3", 4, rem, b, qs, a);
        E(s, "SHF.R.U32.HI @0, RZ, 0x14, $1h", 2, x, e);
        E(s, "LOP3.LUT @0, $0, 0x7ff, RZ, 0xc0, !PT", 1, x);
        E(s, "VIMNMX.U32 @0, $0, 0x1, !PT", 1, x);
        E(s, "SHF.L.U32 @0, $0, 0x14, RZ", 1, x);
        E(s, "IADD @0, $0, $1", 2, x, hx);
        E(s, "IADD @0, $0, 0xfcb00000", 1, x);
        E(s, "MOV ^0, 0x0", 1, h);
        E(s, "MOV @0h, $1", 2, h, x);
        E(s, "MOV ^0, $1", 2, ba, b);
        E(s, "LOP3.LUT @0h, $1h, 0x7fffffff, RZ, 0xc0, !PT", 2, ba, b);
        E(s, "MOV ^0, $1", 2, ra, rem);
        E(s, "LOP3.LUT @0h, $1h, 0x7fffffff, RZ, 0xc0, !PT", 2, ra, rem);
        E(s, "DFMA @0, -$1, $2, $3", 4, t, ba, h, ra);
        E(s, "LOP3.LUT @0, $1, 0x1, RZ, 0xc0, !PT", 2, x, e);
        E(s, "ISETP.NE.AND @0, PT, $1, RZ, PT", 2, pn, x);
        E(s, "DSETP.EQ.AND @0, PT, $1, $2, $0", 3, pn, t, z);
        E(s, "DSETP.GT.OR @0, PT, $1, $2, $3", 4, ps, t, z, pn);
        /* (the direction: away from zero if what is left has a's sign) */
        E(s, "LOP3.LUT @0, $1h, $2h, RZ, 0x3c, !PT", 3, x, rem, a);
        E(s, "ISETP.LT.AND @0, PT, $1, RZ, PT", 2, pn, x);
        E(s, "MOV ^0, 0x1", 1, dl);
        E(s, "MOV @0h, 0x0", 1, dl);
        E(s, "SEL ~0, $0, 0xffffffff, !$1", 2, dl, pn);
        E(s, "SEL @0h, $0h, 0xffffffff, !$1", 2, dl, pn);
        E(s, "SEL ~0, $0, 0x0, $1", 2, dl, ps);
        E(s, "SEL @0h, $0h, 0x0, $1", 2, dl, ps);
        E(s, "SEL ~0, $0, 0x0, $1", 2, dl, pk);
        E(s, "SEL @0h, $0h, 0x0, $1", 2, dl, pk);
        E(s, "IADD.64 @0, $0, $1", 2, e, dl);
        /* (scaled up, where it is to be: exact, or an infinity) */
        for (k2 = 0; k2 < 2; k2++) {
            E(s, gt[k2], 2, p, n);
            E(s, "MOV ^0, 0x0", 1, f);
            E(s, "MOV @0h, 0x3ff00000", 1, f);
            E(s, "SEL @0h, $0h, 0x65700000, !$1", 2, f, p);
            E(s, "DMUL @0, $0, $1", 2, e, f);
        }
        /* (an operand that is a NaN is the result, made a quiet one: b's, or a's if a is one) */
        E(s, "DSETP.NEU.AND @0, PT, $1, $1, PT", 2, p, b0);
        E(s, "SEL ^0, $1, $2, $3", 4, q, b0, e, p);
        E(s, "LOP3.LUT @0, $1h, 0x80000, RZ, 0xfc, !PT", 2, x, b0);
        E(s, "SEL @0h, $1, $2h, $3", 4, q, x, e, p);
        E(s, "DSETP.NEU.AND @0, PT, $1, $1, PT", 2, p, a0);
        E(s, "SEL ~0, $1, $0, $2", 3, q, a0, p);
        E(s, "LOP3.LUT @0, $1h, 0x80000, RZ, 0xfc, !PT", 2, x, a0);
        E(s, "SEL @0h, $1, $0h, $2", 3, q, x, p);
        E(s, "MOV.64 @0, $1", 2, V(s, st, 0), q);
        return;
    }
    if (!st->guard && !getenv("PX_NORN") && na == 2 && (!strcmp(st->name, "sqrt.rn.f64") || !strcmp(st->name, "sqrt.f64"))) {
        int it;
        struct val a0 = R(newv(s, PX_R_B64)), a = R(newv(s, PX_R_B64)), sc = R(newv(s, PX_R_B64)), post = R(newv(s, PX_R_B64)), y = R(newv(s, PX_R_B64));
        struct val one = R(newv(s, PX_R_B64)), half = R(newv(s, PX_R_B64)), t = R(newv(s, PX_R_B64)), e = R(newv(s, PX_R_B64)), h = R(newv(s, PX_R_B64));
        struct val r = R(newv(s, PX_R_B64)), r2 = R(newv(s, PX_R_B64)), lim = R(newv(s, PX_R_B64)), fb = R(newv(s, PX_R_B64)), p = R(newv(s, PX_R_PRED));
        E(s, "MOV.64 @0, $1", 2, a0, VR(s, st, 1, PX_R_B64));
        E(s, "MOV ^0, 0x0", 1, one);
        E(s, "MOV @0h, 0x3ff00000", 1, one);
        E(s, "MOV ^0, 0x0", 1, half);
        E(s, "MOV @0h, 0x3fe00000", 1, half);
        /* (a below 2^-900: times 2^600, and the root times 2^-300) */
        E(s, "MOV.64 @0, $1", 2, sc, one);
        E(s, "MOV.64 @0, $1", 2, post, one);
        E(s, "MOV ^0, 0x0", 1, lim);
        E(s, "MOV @0h, 0x07b00000", 1, lim);
        E(s, "DSETP.LT.AND @0, PT, |$1|, $2, PT", 3, p, a0, lim);
        E(s, "SEL @0h, $0h, 0x65700000, !$1", 2, sc, p);
        E(s, "SEL @0h, $0h, 0x2d300000, !$1", 2, post, p);
        E(s, "DMUL @0, $1, $2", 3, a, a0, sc);
        E(s, "MOV ^0, 0x0", 1, y);
        E(s, "MUFU.RSQ64H @0h, $1h", 2, y, a);
        for (it = 0; it < 3; it++) {
            E(s, "DMUL @0, $1, $2", 3, t, a, y);
            E(s, "DFMA @0, -$1, $2, $3", 4, e, t, y, one);
            E(s, "DMUL @0, $1, $2", 3, h, y, half);
            E(s, "DFMA @0, $1, $2, $0", 3, y, h, e);
        }
        E(s, "DMUL @0, $1, $2", 3, r, a, y);
        E(s, "DMUL @0, $1, $2", 3, h, y, half);
        E(s, "DFMA @0, -$1, $1, $2", 3, e, r, a);
        E(s, "DFMA @0, $1, $2, $3", 4, r2, e, h, r);
        E(s, "DMUL @0, $0, $1", 2, r2, post);
        /* (not a finite root: a itself for a zero, an infinity and a NaN, a NaN for what is below zero) */
        E(s, "MOV.64 @0, $1", 2, fb, a0);
        E(s, "MOV ^0, 0x0", 1, t);
        E(s, "MOV @0h, 0x0", 1, t);
        E(s, "DSETP.LT.AND @0, PT, $1, $2, PT", 3, p, a0, t);
        E(s, "SEL ~0, $0, 0x0, !$1", 2, fb, p);
        E(s, "SEL @0h, $0h, 0xfff80000, !$1", 2, fb, p);
        E(s, "MOV @0h, 0x7ff00000", 1, lim);
        E(s, "DSETP.GEU.AND @0, PT, |$1|, $2, PT", 3, p, r2, lim);
        E(s, "SEL ^0, $1, $2, $3", 4, e, fb, r2, p);
        E(s, "SEL @0h, $1h, $2h, $3", 4, e, fb, r2, p);
        E(s, "MOV.64 @0, $1", 2, V(s, st, 0), e);
        return;
    }
    /* a / b by the reciprocal; a divisor below the smallest normal number is scaled first, and a with it */
    if (na == 3 && !strcmp(st->name, "div.approx.f32")) {
        struct val a = VR(s, st, 1, PX_R_B32), b = VR(s, st, 2, PX_R_B32), tt = R(newv(s, PX_R_B32)), p = R(newv(s, PX_R_PRED));
        struct val bs = R(newv(s, PX_R_B32)), as = R(newv(s, PX_R_B32));
        /* (a divisor that cannot be so small - 1 + 2^x, as ufsm's tanh has it - is not asked: two
           instructions for eight, as ptxas has it) */
        if (f_normal(s, st, 2)) {
            E(s, "MUFU.RCP @0, $1", 2, bs, b);
            E(s, "FMUL @0, $1, $2", 3, V(s, st, 0), a, bs);
            return;
        }
        E(s, "FADD @0, -RZ, |$1|", 2, tt, b);
        E(s, "FSETP.LT.AND @0, PT, $1, 0x800000, PT", 2, p, tt);
        E(s, "FMUL @0, $1, 0x4b800000", 2, bs, b);
        E(s, "FSEL @0, $0, $1, $2", 3, bs, b, p);
        E(s, "MUFU.RCP @0, $0", 1, bs);
        E(s, "FMUL @0, $1, 0x4b800000", 2, as, a);
        E(s, "FSEL @0, $0, $1, $2", 3, as, a, p);
        E(s, "FMUL @0, $1, $2", 3, V(s, st, 0), as, bs);
        return;
    }
    if (na == 2 && !strcmp(st->name, "rsqrt.approx.f32")) {
        struct val a = VR(s, st, 1, PX_R_B32), tt = R(newv(s, PX_R_B32)), p = R(newv(s, PX_R_PRED)), as = R(newv(s, PX_R_B32));
        struct val rs = R(newv(s, PX_R_B32));
        E(s, "FADD @0, -RZ, |$1|", 2, tt, a);
        E(s, "FSETP.LT.AND @0, PT, $1, 0x800000, PT", 2, p, tt);
        E(s, "FMUL @0, $1, 0x4b800000", 2, as, a);
        E(s, "FSEL @0, $0, $1, $2", 3, as, a, p);
        E(s, "MUFU.RSQ @0, $0", 1, as);
        E(s, "FMUL @0, $1, 0x45800000", 2, rs, as);
        E(s, "FSEL @0, $1, $2, $3", 4, V(s, st, 0), rs, as, p);
        return;
    }
    if (na == 3 && (!strcmp(st->name, "min.f64") || !strcmp(st->name, "max.f64"))) {
        struct val a = VR(s, st, 1, PX_R_B64), b = VR(s, st, 2, PX_R_B64), p0 = R(newv(s, PX_R_PRED)), p1 = R(newv(s, PX_R_PRED));
        struct val tmp = R(newv(s, PX_R_B64));
        struct px_minsn *mi;
        if (a.kind != 0 || b.kind != 0) {
            fail(s, "the smaller or larger of a double and zero: not selected yet", st);
            return;
        }
        E(s, st->name[1] == 'i' ? "DSETP.MIN.AND @0, @1, $2, $3, PT" : "DSETP.MAX.AND @0, @1, $2, $3, PT", 4, p0, p1, a, b);
        E(s, "SEL @0, $1, $2, $3", 4, tmp, a, b, p0);
        E(s, "FSEL @0h, $1h, $2h, $3", 4, tmp, a, b, p0);
        /* (both not numbers: the second, made quiet) */
        mi = E(s, "LOP3.LUT @0h, $1h, 0x80000, RZ, 0xfc, !PT", 2, tmp, b);
        mi->guard = p1.v;
        E(s, "MOV.64 @0, $1", 2, V(s, st, 0), tmp);
        return;
    }
    if (na == 2 && !strcmp(st->name, "cvt.ftz.f64.f32")) {
        struct val tt = R(newv(s, PX_R_B32));
        E(s, "FMUL.FTZ @0, $1, 0x3f800000", 2, tt, VR(s, st, 1, PX_R_B32));
        E(s, "F2F.F64.F32 @0, $1", 2, V(s, st, 0), tt);
        return;
    }
    if (na == 1 && !strcmp(st->name, "activemask.b32")) {
        E(s, "VOTE.ANY @0, PT, PT", 1, V(s, st, 0));
        return;
    }
    if (na == 2 && !strcmp(st->name, "clz.b32")) {
        struct val tmp = R(newv(s, PX_R_B32));
        E(s, "FLO.U32 @0, $1", 2, tmp, VR(s, st, 1, PX_R_B32));
        E(s, "IADD @0, -$1, 0x1f", 2, V(s, st, 0), tmp);
        return;
    }
    if (na == 2 && !strcmp(st->name, "clz.b64") && !st->guard) {
        /* (the upper half's leading zeros if it has a bit, else 32 and the lower half's: 31 - FLO of the upper, 63 - FLO
           of the lower - FLO's -1 for no bit gives 64 for 0. Refused, it fell to ptxas: 6 kernels of nwc's warm cache) */
        struct val a = VR(s, st, 1, PX_R_B64), th = R(newv(s, PX_R_B32)), tl = R(newv(s, PX_R_B32)), r = R(newv(s, PX_R_B32));
        struct val p1 = R(newv(s, PX_R_PRED));
        struct px_minsn *mi;
        if (a.kind != 0) {
            fail(s, "the leading zeros of a constant: not selected yet", st);
            return;
        }
        E(s, "FLO.U32 @0, $1h", 2, th, a);
        E(s, "ISETP.NE.U32.AND @0, PT, $1, -0x1, PT", 2, p1, th);
        E(s, "FLO.U32 @0, $1", 2, tl, a);
        E(s, "IADD @0, -$1, 0x3f", 2, r, tl);
        mi = E(s, "IADD @0, -$1, 0x1f", 2, r, th);
        mi->guard = p1.v;
        E(s, "MOV @0, $1", 2, V(s, st, 0), r);
        return;
    }
    if (na == 2 && !strcmp(st->name, "popc.b64")) {
        struct val lo = R(newv(s, PX_R_B32)), hi = R(newv(s, PX_R_B32)), a = VR(s, st, 1, PX_R_B64);
        if (a.kind != 0) {
            fail(s, "the bits of a constant counted: not selected yet", st);
            return;
        }
        E(s, "POPC @0, $1", 2, lo, a);
        E(s, "POPC @0, $1h", 2, hi, a);
        E(s, "IADD @0, $1, $2", 3, V(s, st, 0), lo, hi);
        return;
    }
    /* statements that are one instruction whatever their operands. (A single f32 to f16 / bf16 is the ALU's pack with
       RZ for the upper half, as ptxas has it, not F2F: F2F is a MUFU-class conversion of 32 cycles on sm_86, the pack
       10, on the fp8 decode path.) */
    {
        static const struct {
            const char *ptx, *fmt;
            int kind; /* of a constant source's temporary */
        } one[] = {
            {"cvt.rn.f32.s32", "I2FP.F32.S32 @0, $1", PX_R_B32}, {"cvt.rn.f16.f32", "F2FP.F16.F32.PACK_AB @0, RZ, $1", PX_R_B32},
            {"cvt.f64.f32", "F2F.F64.F32 @0, $1", PX_R_B32}, {"cvt.rn.f32.f64", "F2F.F32.F64 @0, $1", PX_R_B64},
            {"cvt.rn.f32.s64", "I2F.S64 @0, $1", PX_R_B64}, {"cvt.rn.f32.u64", "I2F.U64 @0, $1", PX_R_B64},
            {"cvt.rzi.s32.f32", "F2I.TRUNC.NTZ @0, $1", PX_R_B32}, {"cvt.rzi.ftz.s32.f32", "F2I.FTZ.TRUNC.NTZ @0, $1", PX_R_B32}, {"cvt.rzi.u32.f32", "F2I.U32.TRUNC.NTZ @0, $1", PX_R_B32},
            {"cvt.s32.s8", "PRMT @0, $1, 0x8880, RZ", PX_R_B32}, {"cvt.f32.bf16", "SHF.L.U32 @0, $1, 0x10, RZ", PX_R_B32},
            {"cvt.rn.bf16.f32", "F2FP.BF16.F32.PACK_AB @0, RZ, $1", PX_R_B32}, {"cvt.rn.f64.s64", "I2F.F64.S64 @0, $1", PX_R_B64},
            {"cvt.rn.f64.s32", "I2F.F64 @0, $1", PX_R_B32}, {"cvt.rn.f64.u32", "I2F.F64.U32 @0, $1", PX_R_B32},
            {"cvt.rni.s64.f32", "F2I.S64 @0, $1", PX_R_B32}, {"cvt.rni.f32.f32", "FRND @0, $1", PX_R_B32},
            {"cvt.rpi.f32.f32", "FRND.CEIL @0, $1", PX_R_B32}, {"cvt.rzi.f32.f32", "FRND.TRUNC @0, $1", PX_R_B32},
            {"cvt.rmi.f64.f64", "FRND.F64.FLOOR @0, $1", PX_R_B64}, {"cvt.rpi.f64.f64", "FRND.F64.CEIL @0, $1", PX_R_B64},
            {"cvt.rzi.f64.f64", "FRND.F64.TRUNC @0, $1", PX_R_B64}, {"cvt.rni.f64.f64", "FRND.F64 @0, $1", PX_R_B64},
            {"cvt.rzi.s32.f64", "F2I.F64.TRUNC @0, $1", PX_R_B64}, {"cvt.rni.s64.f64", "F2I.S64.F64 @0, $1", PX_R_B64},
            {"cvt.rzi.s64.f64", "F2I.S64.F64.TRUNC @0, $1", PX_R_B64}, {"cvt.rzi.s64.f32", "F2I.S64.TRUNC @0, $1", PX_R_B32},
            /* (toward zero a value too small to be normal is 0 flushed or not: .ftz changes nothing) */
            {"cvt.rzi.ftz.s64.f32", "F2I.S64.TRUNC @0, $1", PX_R_B32}, {"cvt.rzi.ftz.u32.f32", "F2I.U32.TRUNC.NTZ @0, $1", PX_R_B32},
            {"not.b32", "LOP3.LUT @0, RZ, $1, RZ, 0x33, !PT", PX_R_B32}, {"neg.f64", "DADD @0, -RZ, -$1", PX_R_B64},
            {"abs.f64", "DADD @0, -RZ, |$1|", PX_R_B64}, {"add.f64", "DADD @0, $1, $2", PX_R_B64}, {"sub.f64", "DADD @0, $1, -$2", PX_R_B64},
            {"mul.f64", "DMUL @0, $1, $2", PX_R_B64}, {"fma.rn.f64", "DFMA @0, $1, $2, $3", PX_R_B64},
            {"add.rn.f64", "DADD @0, $1, $2", PX_R_B64}, {"sub.rn.f64", "DADD @0, $1, -$2", PX_R_B64},
            {"mul.rn.f64", "DMUL @0, $1, $2", PX_R_B64},
            {"add.rz.f64", "DADD.RZ @0, $1, $2", PX_R_B64}, {"sub.rz.f64", "DADD.RZ @0, $1, -$2", PX_R_B64}, {"mul.rz.f64", "DMUL.RZ @0, $1, $2", PX_R_B64},
            {"add.rm.f64", "DADD.RM @0, $1, $2", PX_R_B64}, {"sub.rm.f64", "DADD.RM @0, $1, -$2", PX_R_B64}, {"mul.rm.f64", "DMUL.RM @0, $1, $2", PX_R_B64},
            {"add.rp.f64", "DADD.RP @0, $1, $2", PX_R_B64}, {"sub.rp.f64", "DADD.RP @0, $1, -$2", PX_R_B64}, {"mul.rp.f64", "DMUL.RP @0, $1, $2", PX_R_B64},
            {"cvt.rni.s32.f32", "F2I.NTZ @0, $1", PX_R_B32}, {"cvt.rni.u32.f32", "F2I.U32.NTZ @0, $1", PX_R_B32},
            {"add.f16x2", "HADD2 @0, $1, $2", PX_R_B32}, {"sub.f16x2", "HADD2 @0, $1, -$2", PX_R_B32},
            {"mul.f16x2", "HMUL2 @0, $1, $2", PX_R_B32}, {"brev.b32", "BREV @0, $1", PX_R_B32},
            {"popc.b32", "POPC @0, $1", PX_R_B32}, {"prmt.b32", "PRMT @0, $1, $3, $2", PX_R_B32},
            {"shf.r.wrap.b32", "SHF.R.W.U32 @0, $1, $3, $2", PX_R_B32},
            {"shf.l.wrap.b32", "SHF.L.W.U32.HI @0, $1, $3, $2", PX_R_B32},
            {"copysign.f32", "LOP3.LUT @0, $2, 0x80000000, $1, 0xb8, !PT", PX_R_B32},
            {"neg.s64", "IADD.64 @0, RZ, -$1", PX_R_B64},
            {"cvt.rzi.u64.f64", "F2I.U64.F64.TRUNC @0, $1", PX_R_B64}, {"cvt.rzi.u32.f64", "F2I.U32.F64.TRUNC @0, $1", PX_R_B64}, {"cvt.rn.f64.u64", "I2F.F64.U64 @0, $1", PX_R_B64},
            {"cvt.rn.f16x2.e4m3x2", "F2FP.F16.E4M3.UNPACK_B @0, $1", PX_R_B32},
            /* (two floats to a pair of bf16, the first one in the upper half, as ptxas writes it) */
            {"cvt.rn.bf16x2.f32", "F2FP.BF16.F32.PACK_AB @0, $1, $2", PX_R_B32},
            {"cvt.rn.satfinite.e4m3x2.f32", "F2FP.SATFINITE.E4M3.F32.PACK_AB_MERGE_C @0, $1, $2, RZ", PX_R_B32},
            {"cvt.rn.satfinite.e5m2x2.f32", "F2FP.SATFINITE.E5M2.F32.PACK_AB_MERGE_C @0, $1, $2, RZ", PX_R_B32},
            /* (a .b8 register is a machine register whose lowest byte counts) */
            {"cvt.rn.satfinite.e2m1x2.f32", "F2FP.SATFINITE.E2M1.F32.PACK_AB_MERGE_C @0, $1, $2, RZ", PX_R_B32},
            {"cvt.rn.f16x2.e2m1x2", "F2FP.F16.E2M1.UNPACK_B @0, $1", PX_R_B32},
            {"cvt.u16.u8", "LOP3.LUT @0, $1, 0xff, RZ, 0xc0, !PT", PX_R_B32}, {"cvt.u32.u8", "LOP3.LUT @0, $1, 0xff, RZ, 0xc0, !PT", PX_R_B32},
            {"cvt.u8.u32", "LOP3.LUT @0, $1, 0xff, RZ, 0xc0, !PT", PX_R_B32}, {0, 0, 0}};
        int k;
        /* (a funnel shift by a constant has the count in the instruction; PX_NOSHFI: through a register) */
        if (na == 4 && isimm(s, st, 3) && !getenv("PX_NOSHFI") && (!strcmp(st->name, "shf.r.wrap.b32") || !strcmp(st->name, "shf.l.wrap.b32"))) {
            struct val lo = VR(s, st, 1, PX_R_B32), hi = VR(s, st, 2, PX_R_B32);
            E(s, st->name[4] == 'r' ? "SHF.R.W.U32 @0, $1, $2, $3" : "SHF.L.W.U32.HI @0, $1, $2, $3", 4, V(s, st, 0), lo, I(arg(s, st, 3)->v & 31), hi);
            return;
        }
        for (k = 0; one[k].ptx; k++)
            if (!strcmp(st->name, one[k].ptx)) {
                struct val v[4];
                int j;
                v[0] = V(s, st, 0);
                for (j = 1; j < na && j < 4; j++) {
                    v[j] = VR(s, st, j, one[k].kind);
                    if (v[j].kind == 2 && one[k].kind == PX_R_B64) { /* (no zero register of 64 bits) */
                        v[j] = R(newv(s, PX_R_B64));
                        E(s, "MOV ^0, RZ", 1, v[j]);
                        E(s, "MOV @0h, RZ", 1, v[j]);
                    }
                }
                if (na == 2)
                    E(s, one[k].fmt, 2, v[0], v[1]);
                else if (na == 3)
                    E(s, one[k].fmt, 3, v[0], v[1], v[2]);
                else
                    E(s, one[k].fmt, 4, v[0], v[1], v[2], v[3]);
                return;
            }
    }
    if (na == 3 && !strcmp(op, "setp") && !strcmp(t, "f64")) {
        char cc[16];
        size_t k;
        for (k = 0; o.w[1][k] && k < sizeof cc - 1; k++)
            cc[k] = (char)(o.w[1][k] - 'a' + 'A');
        cc[k] = 0;
        sprintf(fmt, "DSETP.%s.AND @0, PT, $1, $2, PT", cc);
        {
            struct val a1 = VR(s, st, 1, PX_R_B64), a2 = VR(s, st, 2, PX_R_B64);   /* (in turn) */
            E(s, fmt, 3, V(s, st, 0), a1, a2);
        }
        return;
    }
    if (na == 3 && !strcmp(op, "setp") && o.n == 3 && !strcmp(t, "u64")) {
        static const char *const cc[][2] = {{"lo", "LT"}, {"ls", "LE"}, {"hi", "GT"}, {"hs", "GE"}, {0, 0}};
        int k;
        for (k = 0; cc[k][0]; k++)
            if (!strcmp(o.w[1], cc[k][0])) {
                sprintf(fmt, "ISETP.%s.U64.AND @0, PT, $1, $2, PT", cc[k][1]);
                {
                    struct val a1 = VR(s, st, 1, PX_R_B64), a2 = VR(s, st, 2, PX_R_B64);   /* (in turn) */
                    E(s, fmt, 3, V(s, st, 0), a1, a2);
                }
                return;
            }
    }
    if (na == 3 && (!strcmp(op, "and") || !strcmp(op, "or") || !strcmp(op, "xor")) && !strcmp(t, "b64")) {
        const char *lut = op[0] == 'a' ? "0xc0" : op[0] == 'o' ? "0xfc" : "0x3c";
        struct val d = V(s, st, 0), a = VR(s, st, 1, PX_R_B64), b = V(s, st, 2), tmp = R(newv(s, PX_R_B64));
        if (a.kind != 0) {
            fail(s, "64-bit logic on a constant: not selected yet", st);
            return;
        }
        if (b.kind == 1) {
            /* (a half the number leaves as it is, or makes all zeros or all ones, is a copy or that number:
               "and.b64 %rd, %rd, -64" kept the upper half by LOP3 with 0xffffffff) */
            int h;
            for (h = 0; h < 2; h++) {
                unsigned long m = h ? (unsigned long)b.imm >> 32 & 0xffffffffUL : (unsigned long)b.imm & 0xffffffffUL;
                int keep = (op[0] == 'a' && m == 0xffffffffUL) || (op[0] != 'a' && m == 0);
                int zero = op[0] == 'a' && m == 0, ones = op[0] == 'o' && m == 0xffffffffUL;
                if (getenv("PX_NOLOP64K"))
                    keep = zero = ones = 0;
                if (keep)
                    E(s, h ? "MOV @0h, $1h" : "MOV @0, $1", 2, tmp, a);
                else if (zero)
                    E(s, h ? "MOV @0h, RZ" : "MOV @0, RZ", 1, tmp);
                else if (ones)
                    E(s, h ? "MOV @0h, 0xffffffff" : "MOV @0, 0xffffffff", 1, tmp);
                else {
                    sprintf(fmt, h ? "LOP3.LUT @0h, $1h, $2, RZ, %s, !PT" : "LOP3.LUT @0, $1, $2, RZ, %s, !PT", lut);
                    E(s, fmt, 3, tmp, a, I(m));
                }
            }
        } else {
            sprintf(fmt, "LOP3.LUT @0, $1, $2, RZ, %s, !PT", lut);
            E(s, fmt, 3, tmp, a, b);
            sprintf(fmt, "LOP3.LUT @0h, $1h, $2h, RZ, %s, !PT", lut);
            E(s, fmt, 3, tmp, a, b);
        }
        E(s, "MOV.64 @0, $1", 2, d, tmp);
        return;
    }
    if (na == 4 && !strcmp(st->name, "selp.f64")) {
        struct val tmp = R(newv(s, PX_R_B64)), a = VR(s, st, 1, PX_R_B64), b = VR(s, st, 2, PX_R_B64);
        if (a.kind != 0 || b.kind != 0) {
            fail(s, "a select of a 64-bit zero: not selected yet", st);
            return;
        }
        E(s, "SEL.64 @0, $1, $2, $3", 4, tmp, a, b, V(s, st, 3));
        E(s, "MOV.64 @0, $1", 2, V(s, st, 0), tmp);
        return;
    }
    if (na == 3 && !strcmp(st->name, "shr.s64") && isimm(s, st, 2)) {
        struct val d = V(s, st, 0), a = VR(s, st, 1, PX_R_B64), tmp = R(newv(s, PX_R_B64));
        unsigned long k = (unsigned long)(V(s, st, 2).imm & 63);
        if (a.kind != 0) {
            fail(s, "a 64-bit shift of a constant: not selected yet", st);
            return;
        }
        if (k < 32) {
            E(s, "SHF.R.S64 @0, $1, $2, $1h", 3, tmp, a, I(k));
            E(s, "SHF.R.S32.HI @0h, RZ, $2, $1h", 3, tmp, a, I(k));
        } else {
            E(s, "SHF.R.S32.HI @0, RZ, $2, $1h", 3, tmp, a, I(k - 32));
            E(s, "SHF.R.S32.HI @0h, RZ, 0x1f, $1h", 2, tmp, a);
        }
        E(s, "MOV.64 @0, $1", 2, d, tmp);
        return;
    }
    /* constants: bank 3, the address is the place in it; cvta.const adds the bank's base (c[0x0][0x120]) */
    if (!strcmp(op, "ld") && has(&o, "const") && o.n == 3 && na == 2) {
        const struct px_opnd *a = arg(s, st, 1);
        char offs[40];
        if (!a || a->kind != PX_O_MEM || a->reg < 0) {
            fail(s, "a constant's address that is not a register: not selected yet", st);
            return;
        }
        offs[0] = 0;
        if (a->off)
            sprintf(offs, a->off < 0 ? "-0x%lx" : "+0x%lx", a->off < 0 ? -a->off : a->off);
        sprintf(fmt, "LDC%s @0, c[0x3][$1%s]", sfx_ld(t), offs);
        E(s, fmt, 2, V(s, st, 0), R(s->rb + a->reg));
        return;
    }
    if (na == 2 && !strcmp(st->name, "cvta.const.u64")) {
        struct val b = R(newv(s, PX_R_B64));
        E(s, SASS_SM8X ? "LDC.64 @0, c[0x0][0x50]" : "LDC.64 @0, c[0x0][0x120]", 1, b);
        E(s, "IADD.64 @0, $1, $2", 3, V(s, st, 0), VR(s, st, 1, PX_R_B64), b);
        return;
    }
    if (na == 2 && !strcmp(op, "red") && o.n == 3 && !strcmp(o.w[1], "add") && !strcmp(t, "f32") && !st->guard) {
        /* A float added where the address says which memory it is: the instruction for global memory says
           in a predicate whether it was that; if not, shared memory (QSPC.E.S: read, add, write if nobody
           wrote in between, the address its low half), then memory an atomic can be done in at all
           (QSPC.E.D: the same with the whole address), and what is left is the thread's own. */
        const struct px_opnd *a = arg(s, st, 0);
        if (a && a->kind == PX_O_MEM && a->reg >= 0) {
            struct val x = VR(s, st, 1, PX_R_B32), ad = R(newv(s, PX_R_B64)), p = R(newv(s, PX_R_PRED));
            struct val old = R(newv(s, PX_R_B32)), nw = R(newv(s, PX_R_B32)), lo = R(newv(s, PX_R_B32));
            int done = s->o->nlab++, l2 = s->o->nlab++, l3 = s->o->nlab++, a1 = s->o->nlab++, a2 = s->o->nlab++;
            struct px_minsn *mi;
            s->o->uses_desc = 1;
            if (a->off) {
                struct val k = R(newv(s, PX_R_B64));
                E(s, "MOV ^0, $1", 2, k, I((px_u64)a->off & 0xffffffffUL));
                E(s, "MOV @0h, $1", 2, k, I((px_u64)a->off >> 32 & 0xffffffffUL));
                E(s, "IADD.64 @0, $1, $2", 3, ad, R(s->rb + a->reg), k);
            } else
                E(s, "MOV.64 @0, $1", 2, ad, R(s->rb + a->reg));
            E(s, "ATOM.E.ADD.F32.FTZ.RN.STRONG.GPU @0, RZ, desc[UR4][$1.64], $2", 3, p, ad, x);
            mi = E(s, "BRA", 0), mi->target = done, mi->guard = p.v;
            E(s, "QSPC.E.S @0, RZ, [$1]", 2, p, ad);
            mi = E(s, "BRA", 0), mi->target = l2, mi->guard = p.v, mi->gneg = 1;
            E(s, "MOV @0, $1", 2, lo, ad);
            mi = newi(s), mi->label = a1;
            E(s, "LDS @0, [$1]", 2, old, lo);
            E(s, "FADD @0, $1, $2", 3, nw, x, old);
            E(s, "ATOMS.CAST.SPIN @0, [$1], $2, $3", 4, p, lo, old, nw);
            mi = E(s, "BRA", 0), mi->target = a1, mi->guard = p.v, mi->gneg = 1;
            mi = E(s, "BRA", 0), mi->target = done;
            mi = newi(s), mi->label = l2;
            E(s, "QSPC.E.D @0, RZ, [$1]", 2, p, ad);
            mi = E(s, "BRA", 0), mi->target = l3, mi->guard = p.v, mi->gneg = 1;
            mi = newi(s), mi->label = a2;
            E(s, "LD.E @0, [$1]", 2, old, ad);
            E(s, "FADD @0, $1, $2", 3, nw, x, old);
            E(s, "ATOM.E.CAST.SPIN PT, @0, [$1], $2, $0", 3, nw, ad, old);
            E(s, "ISETP.EQ.U32.AND @0, PT, $1, 0x1, PT", 2, p, nw);
            mi = E(s, "BRA", 0), mi->target = a2, mi->guard = p.v, mi->gneg = 1;
            mi = E(s, "BRA", 0), mi->target = done;
            mi = newi(s), mi->label = l3;
            E(s, "LD.E @0, desc[UR4][$1.64]", 2, old, ad);
            E(s, "FADD @0, $1, $2", 3, nw, x, old);
            E(s, "ST.E desc[UR4][$1.64], $0", 2, nw, ad);
            mi = newi(s), mi->label = done;
            return;
        }
    }
    if (na == 2 && !strcmp(op, "red") && o.n == 3 && !strcmp(o.w[1], "add") && (!strcmp(t, "u32") || !strcmp(t, "s32"))) {
        const struct px_opnd *a = arg(s, st, 0);
        if (a && a->kind == PX_O_MEM && a->reg >= 0 && !a->off) {
            s->o->uses_desc = 1;
            E(s, "ATOM.E.ADD.STRONG.GPU PT, RZ, desc[UR4][$1.64], $0", 2, VR(s, st, 1, PX_R_B32), R(s->rb + a->reg));
            return;
        }
    }
    if (na == 2 && !strcmp(op, "red") && o.n == 3 && (!strcmp(o.w[1], "min") || !strcmp(o.w[1], "max")) && (!strcmp(t, "u32") || !strcmp(t, "s32"))) {
        const struct px_opnd *a = arg(s, st, 0);
        if (a && a->kind == PX_O_MEM && a->reg >= 0) {
            char offs[40];
            offs[0] = 0;
            if (a->off)
                sprintf(offs, a->off < 0 ? "-0x%lx" : "+0x%lx", a->off < 0 ? -a->off : a->off);
            s->o->uses_desc = 1;
            sprintf(fmt, "ATOM.E.%s%s.STRONG.GPU PT, RZ, desc[UR4][$1.64%s], $0", o.w[1][1] == 'i' ? "MIN" : "MAX", t[0] == 's' ? ".S32" : "", offs);
            E(s, fmt, 2, VR(s, st, 1, PX_R_B32), R(s->rb + a->reg));
            return;
        }
    }
    if (na == 2 && !strcmp(op, "red") && has(&o, "global") && o.n == 4) {
        const struct px_opnd *a = arg(s, st, 0);
        const char *ro = o.w[2], *sf = 0;
        char offs[40], up[8];
        size_t k;
        if (!strcmp(ro, "add"))
            sf = !strcmp(t, "u32") ? "" : !strcmp(t, "s32") ? ".S32" : !strcmp(t, "u64") || !strcmp(t, "s64") ? ".64" : !strcmp(t, "f32") ? ".F32.FTZ.RN" : !strcmp(t, "f64") ? ".F64.RN" : 0;
        else if (!strcmp(ro, "max") || !strcmp(ro, "min"))
            sf = !strcmp(t, "u32") ? "" : !strcmp(t, "s32") ? ".S32" : !strcmp(t, "u64") ? ".64" : !strcmp(t, "s64") ? ".S64" : 0;
        else if (!strcmp(ro, "and") || !strcmp(ro, "or") || !strcmp(ro, "xor"))
            sf = !strcmp(t, "b32") ? "" : !strcmp(t, "b64") ? ".64" : 0;
        if (!sf || !a || a->kind != PX_O_MEM || a->reg < 0) {
            fail(s, "a reduction into memory of a kind not selected yet", st);
            return;
        }
        for (k = 0; ro[k] && k < sizeof up - 1; k++)
            up[k] = (char)(ro[k] - 'a' + 'A');
        up[k] = 0;
        offs[0] = 0;
        if (a->off)
            sprintf(offs, a->off < 0 ? "-0x%lx" : "+0x%lx", a->off < 0 ? -a->off : a->off);
        s->o->uses_desc = 1;
        sprintf(fmt, "REDG.E.%s%s.STRONG.GPU desc[UR4][$1.64%s], $0", up, sf, offs);
        E(s, fmt, 2, VR(s, st, 1, is64(t) ? PX_R_B64 : PX_R_B32), R(s->rb + a->reg));
        return;
    }
    if (!strcmp(st->name, "cp.async.commit_group") && na == 0) {
        E(s, "LDGDEPBAR", 0);
        return;
    }
    if (!strcmp(st->name, "cp.async.wait_group") && na == 1 && isimm(s, st, 0) && V(s, st, 0).imm < 8) {
        sprintf(fmt, "DEPBAR.LE SB0, 0x%lx", (unsigned long)V(s, st, 0).imm);
        E(s, fmt, 0);
        return;
    }
    if (!strcmp(st->name, "cp.async.wait_all") && na == 0) {
        E(s, "LDGDEPBAR", 0);
        E(s, "DEPBAR.LE SB0, 0x0", 0);
        return;
    }
    /* What all the threads of a warp do together. The threads named by a mask take part and the others go
       on after it: MOV Rm, mask; WARPSYNC.COLLECTIVE Rm, L; the operation; ENDCOLLECTIVE; L: (as ptxas -O0
       writes it, and cubit's ptx_lower.rs; -O3 leaves the wrap out where it knows the mask is the whole
       warp, which is not tried here). */
    if (!strcmp(op, "shfl") || !strcmp(op, "redux") || !strcmp(op, "match") || !strcmp(op, "vote") || !strcmp(st->name, "bar.warp.sync")) {
        int nm = !strcmp(op, "shfl") ? 4 : op[0] == 'b' ? 0 : 2, lend = s->o->nlab++;
        struct val m;
        struct px_minsn *mi;
        /* (a shuffle or a reduction whose mask is written as the whole warp stands bare, as ptxas -O3 has
           it; PX_COLLWRAP: wrapped like the others) */
        int bare = (!strcmp(op, "shfl") || !strcmp(op, "redux")) && na == nm + 1 &&
                   ((isimm(s, st, nm) && (V(s, st, nm).imm & 0xfffffffful) == 0xfffffffful) ||
                    (arg(s, st, nm) && arg(s, st, nm)->kind == PX_O_REG && reg_allones(s->f, arg(s, st, nm)->reg))) &&
                   !getenv("PX_COLLWRAP");
        if (st->guard || na != nm + 1) {
            fail(s, "a collective under a guard, or of a form not selected yet", st);
            return;
        }
        if (!bare) {
            m = VR(s, st, nm, PX_R_B32);
            if (m.kind != 0) {
                m = R(newv(s, PX_R_B32));
                E(s, "MOV @0, RZ", 1, m);
            }
            mi = E(s, "WARPSYNC.COLLECTIVE $0,", 1, m);
            mi->target = lend;
            mi->fall = 1;
        }
        if (!strcmp(op, "shfl")) {
            const struct px_opnd *d = arg(s, st, 0);
            const char *mode = o.n > 2 ? o.w[2] : "";
            const char *mn = !strcmp(mode, "bfly") ? "BFLY" : !strcmp(mode, "down") ? "DOWN" : !strcmp(mode, "up") ? "UP" : !strcmp(mode, "idx") ? "IDX" : 0;
            if (!mn || strcmp(t, "b32") || !d || d->kind != PX_O_REG) {
                fail(s, "a shuffle of a kind not selected yet", st);
                return;
            }
            {
                struct val lb = VC(s, st, 2), cl = VC(s, st, 3);
                /* (the instruction holds a lane of 5 bits and a clamp of 13: a larger constant in a register, as ptxas -
                   shfl.sync.bfly with b = -1 is a lane past the warp's, not 31) */
                if (lb.kind == 1 && (lb.imm & 0xffffffffUL) > 0x1f) {
                    struct val r = R(newv(s, PX_R_B32));
                    E(s, "MOV @0, $1", 2, r, lb);
                    lb = r;
                }
                if (cl.kind == 1 && (cl.imm & 0xffffffffUL) > 0x1fff) {
                    struct val r = R(newv(s, PX_R_B32));
                    E(s, "MOV @0, $1", 2, r, cl);
                    cl = r;
                }
                if (d->reg2 >= 0) {
                    sprintf(fmt, "SHFL.%s @0, @1, $2, $3, $4", mn);
                    E(s, fmt, 5, R(s->rb + d->reg2), R(s->rb + d->reg), VR(s, st, 1, PX_R_B32), lb, cl);
                } else {
                    sprintf(fmt, "SHFL.%s PT, @0, $1, $2, $3", mn);
                    E(s, fmt, 4, R(s->rb + d->reg), VR(s, st, 1, PX_R_B32), lb, cl);
                }
            }
        } else if (!strcmp(op, "redux")) {
            const char *ro = o.n > 2 ? o.w[2] : "", *form = 0;
            if (!strcmp(ro, "max"))
                form = !strcmp(t, "u32") ? "REDUX.MAX" : !strcmp(t, "s32") ? "REDUX.MAX.S32" : 0;
            else if (!strcmp(ro, "min"))
                form = !strcmp(t, "u32") ? "REDUX.MIN" : !strcmp(t, "s32") ? "REDUX.MIN.S32" : 0;
            else if (!strcmp(ro, "add"))
                form = !strcmp(t, "u32") ? "REDUX.SUM" : !strcmp(t, "s32") ? "REDUX.SUM.S32" : 0;
            if (!strcmp(t, "b32"))
                form = !strcmp(ro, "xor") ? "REDUX.XOR" : !strcmp(ro, "and") ? "REDUX" : !strcmp(ro, "or") ? "REDUX.OR" : 0;
            if (!form) {
                fail(s, "a warp reduction of a kind not selected yet", st);
                return;
            }
            sprintf(fmt, "%s UR79, $0", form);
            E(s, fmt, 1, VR(s, st, 1, PX_R_B32));
            E(s, "MOV @0, UR79", 1, V(s, st, 0));
        } else if (!strcmp(op, "vote")) {
            const struct px_opnd *ps = arg(s, st, 1);
            if (!ps || ps->kind != PX_O_REG || ps->neg) {
                fail(s, "a vote on a negated predicate: not selected yet", st);
                return;
            }
            if (!strcmp(st->name, "vote.sync.ballot.b32"))
                E(s, "VOTE.ANY @0, PT, $1", 2, V(s, st, 0), R(s->rb + ps->reg));
            else if (!strcmp(st->name, "vote.sync.any.pred"))
                E(s, "VOTE.ANY @0, $1", 2, V(s, st, 0), R(s->rb + ps->reg));
            else if (!strcmp(st->name, "vote.sync.all.pred"))
                E(s, "VOTE.ALL @0, $1", 2, V(s, st, 0), R(s->rb + ps->reg));
            else {
                fail(s, "a vote of a kind not selected yet", st);
                return;
            }
        } else if (!strcmp(op, "match")) {
            if (strcmp(st->name, "match.any.sync.b32")) {
                fail(s, "a match of a kind not selected yet", st);
                return;
            }
            E(s, "MATCH.ANY @0, $1", 2, V(s, st, 0), VR(s, st, 1, PX_R_B32));
        }
        if (bare)
            return;
        E(s, "ENDCOLLECTIVE", 0);
        mi = newi(s);
        mi->label = lend;
        return;
    }
    if ((!strcmp(st->name, "bar.red.or.pred") || !strcmp(st->name, "bar.red.and.pred") || !strcmp(st->name, "bar.red.popc.u32")) && na == 3 && isimm(s, st, 1) &&
        arg(s, st, 2) && arg(s, st, 2)->kind == PX_O_REG) {
        /* (the barrier, and whether any thread of the block had the predicate set, or all, or how many) */
        int popc = st->name[8] == 'p';
        sprintf(fmt, "BAR.RED.%s.DEFER_BLOCKING 0x%lx, %s$0", popc ? "POPC" : st->name[8] == 'a' ? "AND" : "OR", (unsigned long)V(s, st, 1).imm, arg(s, st, 2)->neg ? "!" : "");
        E(s, fmt, 1, R(s->rb + arg(s, st, 2)->reg));
        E(s, popc ? "B2R.RESULT @0" : "B2R.RESULT RZ, @0", 1, V(s, st, 0));
        return;
    }
    if (!strcmp(st->name, "bar.sync") && na == 2 && isimm(s, st, 0) && isimm(s, st, 1)) {
        /* (a barrier for a given number of threads) */
        sprintf(fmt, "BAR.SYNC.DEFER_BLOCKING 0x%lx, 0x%lx", (unsigned long)V(s, st, 0).imm, (unsigned long)V(s, st, 1).imm);
        E(s, "WARPSYNC.ALL", 0);
        E(s, fmt, 0);
        return;
    }
    if (na == 3 && (!strcmp(st->name, "atom.shared.exch.b32") || !strcmp(st->name, "atom.shared.exch.u32"))) {
        const struct px_opnd *a = arg(s, st, 1);
        if (a && a->kind == PX_O_MEM && a->reg >= 0) {
            char offs[40];
            offs[0] = 0;
            if (a->off)
                sprintf(offs, a->off < 0 ? "-0x%lx" : "+0x%lx", a->off < 0 ? -a->off : a->off);
            sprintf(fmt, "ATOMS.EXCH @0, [$1%s], $2", offs);
            E(s, fmt, 3, V(s, st, 0), R(s->rb + a->reg), VR(s, st, 2, PX_R_B32));
            return;
        }
    }
    if (!strcmp(st->name, "bar.sync") && (na == 1 || (na == 2 && isimm(s, st, 1))) && !isimm(s, st, 0)) {
        /* (the barrier's number in a register: read late, so the register holds a scoreboard counter until
           then and a NOP waits for that - an instruction that drains does not, and what came next wrote the
           register before the barrier had read it. No WARPSYNC, as ptxas has none here.) */
        if (na == 2) {
            sprintf(fmt, "BAR.SYNC.DEFER_BLOCKING $0, 0x%lx %%r1", (unsigned long)V(s, st, 1).imm);
            E(s, fmt, 1, VR(s, st, 0, PX_R_B32));
        } else
            E(s, "BAR.SYNC.DEFER_BLOCKING $0 %r1", 1, VR(s, st, 0, PX_R_B32));
        E(s, "NOP %b1", 0);
        return;
    }
    if (na == 2 && !strcmp(st->name, "cvt.rna.tf32.f32") && !st->guard) {
        /* (to 10 bits of mantissa, halves away from zero: half of the last kept bit added to the bits of
           what is a finite number, the 13 bits below cleared) */
        struct val tt = R(newv(s, PX_R_B32)), p = R(newv(s, PX_R_PRED));
        struct px_minsn *mi;
        E(s, "MOV @0, $1", 2, tt, VR(s, st, 1, PX_R_B32));
        E(s, "FSETP.GEU.AND @0, PT, |$1|, 0x7f800000, PT", 2, p, tt);
        mi = E(s, "IADD @0, $0, 0x1000", 1, tt);
        mi->guard = p.v;
        mi->gneg = 1;
        E(s, "LOP3.LUT @0, $1, 0xffffe000, RZ, 0xc0, !PT", 2, V(s, st, 0), tt);
        return;
    }
    if (na == 2 && !strcmp(st->name, "brev.b64")) {
        struct val a = VR(s, st, 1, PX_R_B64), tt = R(newv(s, PX_R_B64));
        E(s, "BREV ^0, $1h", 2, tt, a);
        E(s, "BREV @0h, $1", 2, tt, a);
        E(s, "MOV.64 @0, $1", 2, V(s, st, 0), tt);
        return;
    }
    if (na == 0 && (!strcmp(st->name, "membar.cta") || !strcmp(st->name, "membar.gl") || !strcmp(st->name, "membar.sys"))) {
        if (st->name[7] == 'c')
            E(s, "MEMBAR.SC.CTA", 0);
        else {
            E(s, st->name[7] == 's' ? "MEMBAR.SC.SYS" : "MEMBAR.SC.GPU", 0);
            E(s, "ERRBAR", 0);
            E(s, "CGAERRBAR", 0);
            E(s, "CCTL.IVALL", 0);
        }
        return;
    }
    if (na == 4 && (!strcmp(st->name, "atom.global.cas.b32") || !strcmp(st->name, "atom.global.cas.u32"))) {
        const struct px_opnd *a = arg(s, st, 1);
        if (a && a->kind == PX_O_MEM && a->reg >= 0) {
            char offs[40];
            struct val cmp = V(s, st, 2), nw = V(s, st, 3), tt;
            offs[0] = 0;
            if (a->off)
                sprintf(offs, a->off < 0 ? "-0x%lx" : "+0x%lx", a->off < 0 ? -a->off : a->off);
            /* (both in registers, zero too) */
            if (cmp.kind != 0) {
                tt = R(newv(s, PX_R_B32));
                E(s, "MOV @0, $1", 2, tt, cmp);
                cmp = tt;
            }
            if (nw.kind != 0) {
                tt = R(newv(s, PX_R_B32));
                E(s, "MOV @0, $1", 2, tt, nw);
                nw = tt;
            }
            sprintf(fmt, "ATOMG.E.CAS.STRONG.GPU PT, @0, [$1%s], $2, $3", offs);
            E(s, fmt, 4, V(s, st, 0), R(s->rb + a->reg), cmp, nw);
            return;
        }
    }
    if (na == 3 && (!strcmp(st->name, "atom.global.exch.b32") || !strcmp(st->name, "atom.global.exch.u32"))) {
        const struct px_opnd *a = arg(s, st, 1);
        if (a && a->kind == PX_O_MEM && a->reg >= 0) {
            char offs[40];
            offs[0] = 0;
            if (a->off)
                sprintf(offs, a->off < 0 ? "-0x%lx" : "+0x%lx", a->off < 0 ? -a->off : a->off);
            s->o->uses_desc = 1;
            sprintf(fmt, "ATOMG.E.EXCH.STRONG.GPU PT, @0, desc[UR4][$1.64%s], $2", offs);
            E(s, fmt, 3, V(s, st, 0), R(s->rb + a->reg), VR(s, st, 2, PX_R_B32));
            return;
        }
    }
    if (na == 3 && (!strcmp(st->name, "atom.global.add.u32") || !strcmp(st->name, "atom.global.add.s32"))) {
        const struct px_opnd *a = arg(s, st, 1);
        if (a && a->kind == PX_O_MEM && a->reg >= 0) {
            char offs[40];
            offs[0] = 0;
            if (a->off)
                sprintf(offs, a->off < 0 ? "-0x%lx" : "+0x%lx", a->off < 0 ? -a->off : a->off);
            s->o->uses_desc = 1;
            sprintf(fmt, "ATOMG.E.ADD%s.STRONG.GPU PT, @0, desc[UR4][$1.64%s], $2", st->name[16] == 's' ? ".S32" : "", offs);
            E(s, fmt, 3, V(s, st, 0), R(s->rb + a->reg), VR(s, st, 2, PX_R_B32));
            return;
        }
    }
    if (na == 2 && !strcmp(st->name, "not.b64")) {
        struct val a = VR(s, st, 1, PX_R_B64), d = V(s, st, 0), tt = R(newv(s, PX_R_B64));
        E(s, "LOP3.LUT ^0, RZ, $1, RZ, 0x33, !PT", 2, tt, a);
        E(s, "LOP3.LUT @0h, RZ, $1h, RZ, 0x33, !PT", 2, tt, a);
        E(s, "MOV.64 @0, $1", 2, d, tt);
        return;
    }
    if (na == 2 && !strcmp(st->name, "brev.b32")) {
        E(s, "BREV @0, $1", 2, V(s, st, 0), VR(s, st, 1, PX_R_B32));
        return;
    }
    if (na == 2 && (!strcmp(st->name, "bfind.shiftamt.u64") || !strcmp(st->name, "bfind.u64")) && !st->guard) {
        /* (the upper half's answer if it has a bit, else the lower half's, 32 further) */
        int sh = st->name[6] == 's';
        struct val a = VR(s, st, 1, PX_R_B64), th = R(newv(s, PX_R_B32)), tl = R(newv(s, PX_R_B32)), r = R(newv(s, PX_R_B32));
        struct val p1 = R(newv(s, PX_R_PRED)), p0 = R(newv(s, PX_R_PRED));
        struct px_minsn *mi;
        E(s, sh ? "FLO.U32.SH @0, $1h" : "FLO.U32 @0, $1h", 2, th, a);
        E(s, "ISETP.NE.U32.AND @0, PT, $1, -0x1, PT", 2, p1, th);
        E(s, sh ? "FLO.U32.SH @0, $1" : "FLO.U32 @0, $1", 2, tl, a);
        if (sh) {
            E(s, "ISETP.NE.U32.AND @0, PT, $1, -0x1, PT", 2, p0, tl);
            E(s, "IADD @0, $0, 0x20", 1, tl);
            E(s, "SEL @0, $1, 0xffffffff, $2", 3, r, tl, p0);
            mi = E(s, "MOV @0, $1", 2, r, th);
        } else {
            E(s, "MOV @0, $1", 2, r, tl);
            E(s, "IADD @0, $0, 0x20", 1, th);
            mi = E(s, "MOV @0, $1", 2, r, th);
        }
        mi->guard = p1.v;
        E(s, "MOV @0, $1", 2, V(s, st, 0), r);
        return;
    }
    if (na == 3 && !strcmp(st->name, "atom.global.add.noftz.f16") && !st->guard) {
        /* A half float added in global memory: the word it is in is read, the sum put into its half of the
           word (PRMT), and the word written if nobody wrote in between; the result the half as it was. */
        const struct px_opnd *a = arg(s, st, 1);
        if (a && a->kind == PX_O_MEM && a->reg >= 0) {
            struct val ad = R(newv(s, PX_R_B64)), cur = R(newv(s, PX_R_B32)), sel = R(newv(s, PX_R_B32)), pm = R(newv(s, PX_R_B32));
            struct val sum = R(newv(s, PX_R_B32)), nw = R(newv(s, PX_R_B32)), got = R(newv(s, PX_R_B32)), sh = R(newv(s, PX_R_B32));
            struct val p = R(newv(s, PX_R_PRED)), x = R(newv(s, PX_R_B32));
            int again = s->o->nlab++;
            struct px_minsn *mi;
            s->o->uses_desc = 1;
            E(s, "MOV @0, $1", 2, x, V(s, st, 2));
            if (a->off) {
                struct val k = R(newv(s, PX_R_B64));
                E(s, "MOV ^0, $1", 2, k, I((px_u64)a->off & 0xffffffffUL));
                E(s, "MOV @0h, $1", 2, k, I((px_u64)a->off >> 32 & 0xffffffffUL));
                E(s, "IADD.64 @0, $1, $2", 3, ad, R(s->rb + a->reg), k);
            } else
                E(s, "MOV.64 @0, $1", 2, ad, R(s->rb + a->reg));
            E(s, "LOP3.LUT @0, $1, 0x2, RZ, 0xc0, !PT", 2, sel, ad);
            E(s, "LOP3.LUT ~0, $0, 0xfffffffd, RZ, 0xc0, !PT", 1, ad);
            E(s, "LDG.E @0, desc[UR4][$1.64]", 2, cur, ad);
            E(s, "ISETP.EQ.U32.AND @0, PT, $1, RZ, PT", 2, p, sel);
            E(s, "SHF.L.U32 @0, $1, 0x3, RZ", 2, sh, sel);
            E(s, "MOV @0, 0x3254", 1, pm);
            E(s, "SEL @0, $0, 0x7610, $1", 2, pm, p);
            mi = newi(s), mi->label = again;
            E(s, "HADD2 @0, $1, $2.H0_H0", 3, sum, cur, x);
            E(s, "PRMT @0, $1, $2, $3", 4, nw, cur, pm, sum);
            E(s, "ATOMG.E.CAS.STRONG.GPU PT, @0, [$1], $2, $3", 4, got, ad, cur, nw);
            E(s, "ISETP.NE.U32.AND @0, PT, $1, $2, PT", 3, p, got, cur);
            E(s, "MOV @0, $1", 2, cur, got);
            mi = E(s, "BRA", 0), mi->target = again, mi->guard = p.v;
            E(s, "SHF.R.U32.HI @0, RZ, $1, $2", 3, V(s, st, 0), sh, got);
            return;
        }
    }
    if (!strcmp(st->name, "bar.arrive") && na == 2 && isimm(s, st, 1) && !st->guard) {
        /* (arriving at a barrier without waiting; its number in a register is read late, as bar.sync's) */
        if (isimm(s, st, 0)) {
            sprintf(fmt, "BAR.ARV 0x%lx, 0x%lx", (unsigned long)V(s, st, 0).imm, (unsigned long)V(s, st, 1).imm);
            E(s, fmt, 0);
        } else {
            E(s, "WARPSYNC.ALL", 0);
            sprintf(fmt, "BAR.ARV $0, 0x%lx %%r1", (unsigned long)V(s, st, 1).imm);
            E(s, fmt, 1, VR(s, st, 0, PX_R_B32));
            E(s, "NOP %b1", 0);
        }
        return;
    }
    if (na == 0 && !st->guard && (!strcmp(st->name, "barrier.cluster.arrive.release.aligned") || !strcmp(st->name, "barrier.cluster.wait.acquire.aligned") ||
                                  !strcmp(st->name, "barrier.cluster.arrive.aligned") || !strcmp(st->name, "barrier.cluster.wait.aligned"))) {
        /* The barrier of a cluster. c[0x0][0x36c] is 1 where the kernel runs in clusters; where it does not,
           arriving is nothing and waiting is the block's barrier 0. */
        struct val f = R(newv(s, PX_R_B32)), p = R(newv(s, PX_R_PRED));
        int l1 = s->o->nlab++, l2 = s->o->nlab++;
        struct px_minsn *mi;
        E(s, "LDC @0, c[0x0][0x36c]", 1, f);
        E(s, "ISETP.EQ.U32.AND @0, PT, $1, 0x1, PT", 2, p, f);
        mi = E(s, "BRA", 0), mi->target = l1, mi->guard = p.v, mi->gneg = 1;
        if (st->name[16] == 'a') {
            if (strstr(st->name, "release")) {
                /* (ptxas has the first of these only in kernels with mbarriers) */
                E(s, "MEMBAR.ALL.CTA", 0);
                E(s, "MEMBAR.ALL.GPU", 0);
                E(s, "ERRBAR", 0);
                E(s, "CGAERRBAR", 0);
            }
            /* (and a branch over a NOP whose place the kernel's attributes name: px_elf.c) */
            E(s, "UCGABAR_ARV", 0);
            mi = E(s, "BRA", 0), mi->target = l1;
            E(s, "NOP", 0);
            mi = newi(s), mi->label = l1;
        } else {
            E(s, "UCGABAR_WAIT", 0);
            if (strstr(st->name, "acquire"))
                E(s, "CCTL.IVALL", 0);
            mi = E(s, "BRA", 0), mi->target = l2;
            mi = newi(s), mi->label = l1;
            E(s, "BAR.SYNC.DEFER_BLOCKING 0x0", 0);
            mi = newi(s), mi->label = l2;
        }
        return;
    }
    if (na == 3 && (!strcmp(st->name, "mapa.shared::cluster.u32") || !strcmp(st->name, "mapa.u32")) && !isimm(s, st, 1)) {
        /* (the address of the same place in the shared memory of another block of the cluster: its rank in
           the address's upper byte) */
        struct val rk = R(newv(s, PX_R_B32));
        E(s, "MOV @0, $1", 2, rk, V(s, st, 2));
        E(s, "PRMT @0, $1, 0x654, $2", 3, V(s, st, 0), rk, VR(s, st, 1, PX_R_B32));
        return;
    }
    if (na == 0 && !st->guard && (!strcmp(st->name, "fence.acq_rel.cluster") || !strcmp(st->name, "fence.sc.cluster"))) {
        E(s, st->name[6] == 's' ? "MEMBAR.SC.GPU" : "MEMBAR.ALL.GPU", 0);
        E(s, "ERRBAR", 0);
        E(s, "CGAERRBAR", 0);
        E(s, "CCTL.IVALL", 0);
        return;
    }
    if (na == 2 && (!strncmp(st->name, "st.shared::cluster.", 19) || !strncmp(st->name, "ld.shared::cluster.", 19)) && !st->guard && !SASS_SM8X &&
        (!strcmp(t, "u32") || !strcmp(t, "s32") || !strcmp(t, "b32") || !strcmp(t, "f32"))) {
        /* (a block's shared memory from another block of the cluster: the address with the shared window's
           upper half, as any memory) */
        int ld = st->name[0] == 'l';
        const struct px_opnd *a = arg(s, st, ld ? 1 : 0);
        if (a && a->kind == PX_O_MEM && a->reg >= 0) {
            struct val ad = R(newv(s, PX_R_B64));
            char offs[40];
            offs[0] = 0;
            if (a->off)
                sprintf(offs, a->off < 0 ? "-0x%lx" : "+0x%lx", a->off < 0 ? -a->off : a->off);
            E(s, "MOV ^0, $1", 2, ad, R(s->rb + a->reg));
            E(s, "S2R @0h, SR_SWINHI", 1, ad);
            sprintf(fmt, ld ? "LD.E @0, [$1%s]" : "ST.E [$1%s], $0", offs);
            E(s, fmt, 2, ld ? V(s, st, 0) : VR(s, st, 1, PX_R_B32), ad);
            return;
        }
    }
    if (sel_tc5(s, st, na))
        return;
    /* The barriers that count arrivals and bytes (mbarrier): 8 bytes of shared memory, their address in a
       register (it may be another block's, and differ from thread to thread), for the one that sets it in UR8. Each of these instructions is named in the kernel's attributes (px_elf.c). */
    if (!strncmp(st->name, "mbarrier.", 9) && !st->guard && na >= 2) {
        int k, am = -1;
        const struct px_opnd *a;
        struct px_minsn *mi;
        for (k = 0; k < na; k++)
            if (arg(s, st, k) && arg(s, st, k)->kind == PX_O_MEM)
                am = k;
        a = am >= 0 ? arg(s, st, am) : 0;
        if (a && a->reg >= 0 && !a->off) {
            struct val ad = R(s->rb + a->reg);
            if (!strcmp(st->name, "mbarrier.init.shared::cta.b64") && na == 2 && am == 0) {
                /* (the count as the barrier keeps it: 0x100000 less it, in bits 1 and up and in bits 43 and up) */
                struct val v = R(newv(s, PX_R_B32)), lo = R(newv(s, PX_R_B32)), hi = R(newv(s, PX_R_B32));
                int i2, async = 0;
                for (i2 = 0; i2 < s->f->nst; i2++)
                    async |= s->f->st[i2].kind == PX_S_INSN && !strncmp(s->f->st[i2].name, "st.async", 8);
                E(s, "MOV @0, $1", 2, v, V(s, st, 1));
                E(s, "IADD @0, -$0, 0x100000", 1, v);
                E(s, "SHF.L.U32 @0, $1, 0x1, RZ", 2, lo, v);
                E(s, "SHF.L.U32 @0, $1, 0xb, RZ", 2, hi, v);
                E(s, "R2UR UR8, $0", 1, ad);
                E(s, "R2UR UR10, $0", 1, lo);
                E(s, "R2UR UR11, $0", 1, hi);
                /* (the scoreboard as ptxas sets it: these are late, and draining does not wait for them) */
                if (async)
                    E(s, "FENCE.VIEW.ASYNC.S %w2", 0);
                E(s, "SYNCS.EXCH.64 URZ, [UR8], UR10 %b2 %w3 %r4", 0);
                E(s, "NOP %b3 %b4", 0);
                return;
            }
            if (!strcmp(st->name, "mbarrier.arrive.expect_tx.shared::cta.b64") && na == 3 && am == 1) {
                E(s, "SYNCS.ARRIVE.TRANS64 RZ, [$0+URZ], $1 %r1", 2, ad, VR(s, st, 2, PX_R_B32));
                E(s, "NOP %b1", 0);
                return;
            }
            if (!strcmp(st->name, "mbarrier.arrive.release.cluster.shared::cluster.b64") && na == 2 && am == 1) {
                E(s, "MEMBAR.ALL.CTA", 0);
                E(s, "MEMBAR.ALL.GPU", 0);
                E(s, "ERRBAR", 0);
                E(s, "CGAERRBAR", 0);
                E(s, "SYNCS.ARRIVE.TRANS64.RED.A1T0 RZ, [$0+URZ], RZ %r1", 1, ad);
                E(s, "NOP %b1", 0);
                return;
            }
            if ((!strcmp(st->name, "mbarrier.try_wait.parity.acquire.cluster.shared::cta.b64") || !strcmp(st->name, "mbarrier.try_wait.parity.shared::cta.b64")) &&
                na == 3 && am == 1 && arg(s, st, 0)->kind == PX_O_REG) {
                struct val par = R(newv(s, PX_R_B32)), p = R(s->rb + arg(s, st, 0)->reg);
                E(s, "MOV @0, $1", 2, par, V(s, st, 2));
                E(s, "SHF.L.U32 @0, $0, 0x1f, RZ", 1, par);
                /* (its predicate comes late, and an instruction that drains does not wait for it: a scoreboard
                   counter, and a NOP that waits for that) */
                E(s, "SYNCS.PHASECHK.TRANS64.TRYWAIT @0, [$2+URZ], $1 %w0", 3, p, par, ad);
                E(s, "NOP %b0", 0);
                if (strstr(st->name, "acquire")) {
                    mi = E(s, "CCTL.IVALL", 0);
                    mi->guard = p.v;
                }
                return;
            }
        }
    }
    if (na == 0 && !st->guard && !strcmp(st->name, "fence.mbarrier_init.release.cluster"))
        return; /* (nothing of its own: ptxas has none either) */
    if (na == 3 && !st->guard && !strcmp(st->name, "st.async.shared::cluster.mbarrier::complete_tx::bytes.u32") && arg(s, st, 0)->kind == PX_O_MEM &&
        arg(s, st, 2)->kind == PX_O_MEM && arg(s, st, 0)->reg >= 0 && arg(s, st, 2)->reg >= 0 && !arg(s, st, 0)->off && !arg(s, st, 2)->off) {
        /* (a store that the barrier counts when it is done: the two addresses as one pair of registers) */
        struct val pr = R(newv(s, PX_R_B64));
        E(s, "MOV ^0, $1", 2, pr, R(s->rb + arg(s, st, 0)->reg));
        E(s, "MOV @0h, $1", 2, pr, R(s->rb + arg(s, st, 2)->reg));
        E(s, "STAS [$0.64], $1 %r0", 2, pr, VR(s, st, 1, PX_R_B32));
        E(s, "NOP %b0", 0);
        return;
    }
    if (na == 2 && !strcmp(st->name, "bfind.u32")) {
        E(s, "FLO.U32 @0, $1", 2, V(s, st, 0), VR(s, st, 1, PX_R_B32));
        return;
    }
    if (na == 2 && !strcmp(st->name, "bfind.shiftamt.u32")) {
        E(s, "FLO.U32.SH @0, $1", 2, V(s, st, 0), VR(s, st, 1, PX_R_B32));
        return;
    }
    if (!strcmp(st->name, "bar.sync") && na == 1 && isimm(s, st, 0)) {
        if (getenv("PX_BARWS"))
            E(s, "WARPSYNC.ALL", 0);
        E(s, "BAR.SYNC.DEFER_BLOCKING $0", 1, V(s, st, 0));
        return;
    }
    /* The matrix products of a warp. The fragments are vectors of registers that follow each other: d, a, b, c;
       the block-scaled kinds take the two scale words after them (their selectors {0, 0} only). */
    if (!strcmp(op, "mma") && !has(&o, "sp::ordered_metadata")) {
        static const struct {
            const char *ptx, *fmt;
            int nd, na, nb, scaled;
        } mm[] = {
            {"mma.sync.aligned.m16n8k16.row.col.f32.f16.f16.f32", "HMMA.16816.F32 @0, $1, $2, $3", 4, 4, 2, 0},
            {"mma.sync.aligned.m16n8k16.row.col.f16.f16.f16.f16", "HMMA.16816.F16 @0, $1, $2, $3", 2, 4, 2, 0},
            {"mma.sync.aligned.m16n8k16.row.col.f32.bf16.bf16.f32", "HMMA.16816.F32.BF16 @0, $1, $2, $3", 4, 4, 2, 0},
            {"mma.sync.aligned.m16n8k8.row.col.f32.tf32.tf32.f32", "HMMA.1688.F32.TF32 @0, $1, $2, $3", 4, 4, 2, 0},
            {"mma.sync.aligned.m16n8k32.row.col.s32.s8.s8.s32", "IMMA.16832.S8.S8 @0, $1.ROW, $2.COL, $3", 4, 4, 2, 0},
            {"mma.sync.aligned.m16n8k32.row.col.f32.e4m3.e4m3.f32", "QMMA.16832.F32.E4M3.E4M3 @0, $1, $2, $3", 4, 4, 2, 0},
            {"mma.sync.aligned.m16n8k32.row.col.f32.e4m3.e5m2.f32", "QMMA.16832.F32.E4M3.E5M2 @0, $1, $2, $3", 4, 4, 2, 0},
            {"mma.sync.aligned.m16n8k32.row.col.f32.e5m2.e4m3.f32", "QMMA.16832.F32.E5M2.E4M3 @0, $1, $2, $3", 4, 4, 2, 0},
            {"mma.sync.aligned.m16n8k32.row.col.f32.e5m2.e5m2.f32", "QMMA.16832.F32.E5M2.E5M2 @0, $1, $2, $3", 4, 4, 2, 0},
            {"mma.sync.aligned.m16n8k64.row.col.kind::mxf4.block_scale.scale_vec::2X.f32.e2m1.e2m1.f32.ue8m0",
             "OMMA.SF.16864.F32.E2M1.E2M1.E8 @0, $1, $2, $3, $4, $5, URZ", 4, 4, 2, 1},
            {"mma.sync.aligned.m16n8k64.row.col.kind::mxf4nvf4.block_scale.scale_vec::4X.f32.e2m1.e2m1.f32.ue8m0",
             "OMMA.SF.16864.F32.E2M1.E2M1.E8.4X @0, $1, $2, $3, $4, $5, URZ", 4, 4, 2, 1},
            {"mma.sync.aligned.m16n8k32.row.col.kind::mxf8f6f4.block_scale.scale_vec::1X.f32.e4m3.e4m3.f32.ue8m0",
             "QMMA.SF.16832.F32.E4M3.E4M3.E8 @0, $1, $2, $3, $4, $5, URZ", 4, 4, 2, 1},
            {"mma.sync.aligned.m16n8k64.row.col.kind::mxf4nvf4.block_scale.scale_vec::4X.f32.e2m1.e2m1.f32.ue4m3",
             "OMMA.SF.16864.F32.E2M1.E2M1.UE4M3.4X @0, $1, $2, $3, $4, $5, URZ", 4, 4, 2, 1},
            {0, 0, 0, 0, 0, 0}};
        int k;
        for (k = 0; mm[k].ptx && strcmp(mm[k].ptx, st->name); k++)
            ;
        if (mm[k].ptx && na == (mm[k].scaled ? 8 : 4) && !st->guard) {
            const struct px_opnd *dv = arg(s, st, 0);
            struct val a, b, c, d;
            int j, sa, sb;
            char mf[PX_MTEXT];
            if (!dv || dv->kind != PX_O_VEC || dv->n != mm[k].nd) {
                fail(s, "a matrix product whose result is not a vector of the length expected", st);
                return;
            }
            for (j = 1; j <= dv->n; j++)
                if (dv[j].kind != PX_O_REG) {
                    fail(s, "a matrix product whose result is not in registers", st);
                    return;
                }
            sa = mm[k].scaled ? scale_sel(s, st, 5) : 0;
            sb = mm[k].scaled ? scale_sel(s, st, 7) : 0;
            if (sa < 0 || sb < 0) {
                fail(s, "a block-scaled matrix product with a thread selector: not selected yet", st);
                return;
            }
            if (SASS_SM10X && !strncmp(mm[k].fmt, "QMMA.16832.F32.", 15)) {
                /* sm_100 / sm_103 have no fp8 mma.sync: as ptxas, each fp8 pair to f16 (F2FP.F16.Ex.UNPACK_B, exact)
                   and two HMMA.16816.F32, k 0..15 then 16..31. a's register j holds k 4t..4t+3 of its row: its
                   lower half (4t, 4t+1) is HMMA's k 2t, its upper half (4t+2, 4t+3) HMMA's 2t+8, b's likewise -
                   the same order of k for both, so the sums are the same products */
                static const char *const in4[] = {"^0", "@0x", "@0y", "@0z"};
                const struct px_opnd *av = arg(s, st, 1), *bv = arg(s, st, 2);
                const char *ta = mm[k].fmt + 15, *tb = mm[k].fmt + 20;
                struct val ah[2], bh[2], d1;
                int h, q;
                char f[80];
                if (!av || av->kind != PX_O_VEC || av->n != 4 || !bv || bv->kind != PX_O_VEC || bv->n != 2) {
                    fail(s, "an fp8 matrix product whose operands are not vectors of registers", st);
                    return;
                }
                for (j = 1; j <= 4; j++)
                    if (av[j].kind != PX_O_REG || av[j].reg2 >= 0 || av[j].neg || (j <= 2 && (bv[j].kind != PX_O_REG || bv[j].reg2 >= 0 || bv[j].neg))) {
                        fail(s, "an fp8 matrix product whose operands are not vectors of registers", st);
                        return;
                    }
                c = gather(s, st, 3, 4);
                if (c.kind == 3)
                    return;
                for (h = 0; h < 2; h++) {
                    ah[h] = R(newv(s, PX_R_B128));
                    bh[h] = R(newv(s, PX_R_B64));
                    for (q = 0; q < 4; q++) {
                        /* member q: a[2h + (q & 1)], its upper half for q >= 2 */
                        sprintf(f, "F2FP.F16.%.4s.UNPACK_B %s, $1%s", ta, in4[q], q >= 2 ? ".H1" : "");
                        E(s, f, 2, ah[h], R(s->rb + av[1 + 2 * h + (q & 1)].reg));
                    }
                    for (q = 0; q < 2; q++) {
                        sprintf(f, "F2FP.F16.%.4s.UNPACK_B %s, $1%s", tb, q ? "@0h" : "^0", q ? ".H1" : "");
                        E(s, f, 2, bh[h], R(s->rb + bv[1 + h].reg));
                    }
                }
                d1 = R(newv(s, PX_R_B128));
                E(s, "HMMA.16816.F32 @0, $1, $2, $3", 4, d1, ah[0], bh[0], c);
                d = R(newv(s, PX_R_B128));
                E(s, "HMMA.16816.F32 @0, $1, $2, $3", 4, d, ah[1], bh[1], d1);
                scatter(s, st, 0, d);
                return;
            }
            a = gather(s, st, 1, mm[k].na);
            b = gather(s, st, 2, mm[k].nb);
            if ((!mm[k].scaled || !getenv("PX_NOMMARZSF")) && (!strncmp(mm[k].fmt, "HMMA", 4) || (mm[k].scaled && strstr(mm[k].fmt, ".F32."))) && zero_vec(s, st, 3, mm[k].nd)) {
                c.kind = 2, c.pack = 0, c.v = -1, c.imm = 0;
            } else
                c = gather(s, st, 3, mm[k].nd);
            if (a.kind == 3 || b.kind == 3 || c.kind == 3)
                return;
            d = R(newv(s, mm[k].nd == 4 ? PX_R_B128 : PX_R_B64));
            if (mm[k].scaled && (sa || sb)) {
                /* which byte of each scale word: a's in bits 0 to 2 of a uniform register, b's from bit 3. Each
                   selector has a uniform register of its own, set once in front of the kernel (px_cc), as
                   ptxas has it: "UMOV UR6, n" in front of each product waited 15 cycles for the register, 196
                   times in one of ultra's conv kernels, 2940 of its 16611 stall cycles. PX_NOSELUR, and the
                   selectors beyond the twelfth: UR6 set in front of the product, as before. */
                unsigned sv = (unsigned)(sa | sb << 3);
                int q;
                for (q = 0; q < s->o->nselur && s->o->selur[q] != sv; q++)
                    ;
                if (q == s->o->nselur && q < s->selmax && sv < 256)
                    s->o->selur[s->o->nselur++] = (unsigned char)sv;
                strcpy(mf, mm[k].fmt);
                if (q < s->o->nselur)
                    sprintf(strstr(mf, "URZ"), "UR%d", px_selur(q));
                else {
                    char um[40];
                    /* (UR8 is set in front of each of its readers by whoever else uses it) */
                    sprintf(um, "UMOV UR%d, 0x%x", s->selmax ? 8 : 6, sv);
                    E(s, um, 0);
                    sprintf(strstr(mf, "URZ"), "UR%d", s->selmax ? 8 : 6);
                }
                {
                    struct val sa = VR(s, st, 4, PX_R_B32), sb = VR(s, st, 6, PX_R_B32);   /* (in turn) */
                    E(s, mf, 6, d, a, b, c, sa, sb);
                }
            } else if (mm[k].scaled) {
                struct val sa = VR(s, st, 4, PX_R_B32), sb = VR(s, st, 6, PX_R_B32);   /* (in turn) */
                E(s, mm[k].fmt, 6, d, a, b, c, sa, sb);
            } else
                E(s, mm[k].fmt, 4, d, a, b, c);
            scatter(s, st, 0, d);
            return;
        }
    }
    /* the sparse block-scaled product: d, a, b (4), c, the metadata, its selector (a constant), the two scales.
       The metadata and a's scale are a pair of registers (read off ptxas -O3), and two idle instructions follow. */
    {
        static const char *const spm[][2] = {
            {"mma.sp::ordered_metadata.sync.aligned.m16n8k128.row.col.kind::mxf4nvf4.block_scale.scale_vec::4X.f32.e2m1.e2m1.f32.ue8m0", "OMMA.SF.SP.168128.F32.E2M1.E2M1.E8.4X"},
            {"mma.sp::ordered_metadata.sync.aligned.m16n8k128.row.col.kind::mxf4.block_scale.scale_vec::2X.f32.e2m1.e2m1.f32.ue8m0", "OMMA.SF.SP.168128.F32.E2M1.E2M1.E8"},
            {"mma.sp::ordered_metadata.sync.aligned.m16n8k64.row.col.kind::mxf8f6f4.block_scale.scale_vec::1X.f32.e4m3.e4m3.f32.ue8m0", "QMMA.SF.SP.16864.F32.E4M3.E4M3.E8"},
            {0, 0}};
        for (spk = 0; spm[spk][0] && strcmp(spm[spk][0], st->name); spk++)
            ;
        spmn = spm[spk][1];
    }
    if (spmn && na == 10 && !st->guard && isimm(s, st, 5) && scale_sel(s, st, 7) == 0 && scale_sel(s, st, 9) == 0) {
        const struct px_opnd *dv = arg(s, st, 0);
        struct val a = gather(s, st, 1, 4), b, c, d, ms = R(newv(s, PX_R_B64));
        int j;
        if (a.kind == 3)
            return;
        b = gather(s, st, 2, 4);
        if (b.kind == 3)
            return;
        c = gather(s, st, 3, 4);
        if (c.kind == 3 || !dv || dv->kind != PX_O_VEC || dv->n != 4)
            return;
        for (j = 1; j <= 4; j++)
            if (dv[j].kind != PX_O_REG) {
                fail(s, "a matrix product whose result is not in registers", st);
                return;
            }
        d = R(newv(s, PX_R_B128));
        E(s, "MOV ^0, $1", 2, ms, V(s, st, 4));
        E(s, "MOV @0h, $1", 2, ms, V(s, st, 6));
        sprintf(fmt, "%s @0, $1, $2, $3, $4, $5, URZ, 0x%lx", spmn, (unsigned long)V(s, st, 5).imm);
        E(s, fmt, 6, d, a, b, c, ms, VR(s, st, 8, PX_R_B32));
        E(s, "@!UPT UIADD3 URZ, UPT, UPT, URZ, URZ, URZ", 0);
        E(s, "@!UPT UIADD3 URZ, UPT, UPT, URZ, URZ, URZ", 0);
        scatter(s, st, 0, d);
        return;
    }
    /* the sparse products without scales: d, a, b, c, the metadata (one register), its selector (a constant, the
       two bits at 48). ptxas writes HMMA.SP / QMMA.SP with the metadata in the operand at 40. */
    if (!strcmp(op, "mma") && has(&o, "sp::ordered_metadata") && na == 6 && !st->guard && isimm(s, st, 5) &&
        V(s, st, 5).imm < 4) {
        static const struct {
            const char *ptx, *mn;
            int nd, na, nb;
        } sm[] = {
            {"mma.sp::ordered_metadata.sync.aligned.m16n8k32.row.col.f32.bf16.bf16.f32", "HMMA.SP.16832.F32.BF16", 4, 4, 4},
            {"mma.sp::ordered_metadata.sync.aligned.m16n8k32.row.col.f32.f16.f16.f32", "HMMA.SP.16832.F32", 4, 4, 4},
            {"mma.sp::ordered_metadata.sync.aligned.m16n8k32.row.col.f16.f16.f16.f16", "HMMA.SP.16832.F16", 2, 4, 4},
            {"mma.sp::ordered_metadata.sync.aligned.m16n8k16.row.col.f32.bf16.bf16.f32", "HMMA.SP.16816.F32.BF16", 4, 2, 2},
            {"mma.sp::ordered_metadata.sync.aligned.m16n8k16.row.col.f32.f16.f16.f32", "HMMA.SP.16816.F32", 4, 2, 2},
            {"mma.sp::ordered_metadata.sync.aligned.m16n8k16.row.col.f16.f16.f16.f16", "HMMA.SP.16816.F16", 2, 2, 2},
            {"mma.sp::ordered_metadata.sync.aligned.m16n8k16.row.col.f32.tf32.tf32.f32", "HMMA.SP.16816.F32.TF32", 4, 4, 4},
            {"mma.sp::ordered_metadata.sync.aligned.m16n8k8.row.col.f32.tf32.tf32.f32", "HMMA.SP.1688.F32.TF32", 4, 2, 2},
            {"mma.sp::ordered_metadata.sync.aligned.m16n8k64.row.col.kind::f8f6f4.f32.e4m3.e4m3.f32", "QMMA.SP.16864.F32.E4M3.E4M3", 4, 4, 4},
            {"mma.sp::ordered_metadata.sync.aligned.m16n8k64.row.col.kind::f8f6f4.f32.e4m3.e5m2.f32", "QMMA.SP.16864.F32.E4M3.E5M2", 4, 4, 4},
            {"mma.sp::ordered_metadata.sync.aligned.m16n8k64.row.col.kind::f8f6f4.f32.e5m2.e4m3.f32", "QMMA.SP.16864.F32.E5M2.E4M3", 4, 4, 4},
            {"mma.sp::ordered_metadata.sync.aligned.m16n8k64.row.col.kind::f8f6f4.f32.e5m2.e5m2.f32", "QMMA.SP.16864.F32.E5M2.E5M2", 4, 4, 4},
            {0, 0, 0, 0, 0}};
        int k;
        for (k = 0; sm[k].ptx && strcmp(sm[k].ptx, st->name); k++)
            ;
        if (sm[k].ptx) {
            const struct px_opnd *dv = arg(s, st, 0);
            struct val a, b, c, d;
            int j;
            if (!dv || dv->kind != PX_O_VEC || dv->n != sm[k].nd) {
                fail(s, "a matrix product whose result is not a vector of the length expected", st);
                return;
            }
            for (j = 1; j <= dv->n; j++)
                if (dv[j].kind != PX_O_REG) {
                    fail(s, "a matrix product whose result is not in registers", st);
                    return;
                }
            a = gather(s, st, 1, sm[k].na);
            b = gather(s, st, 2, sm[k].nb);
            c = gather(s, st, 3, sm[k].nd);
            if (a.kind == 3 || b.kind == 3 || c.kind == 3)
                return;
            d = R(newv(s, sm[k].nd == 4 ? PX_R_B128 : PX_R_B64));
            sprintf(fmt, "%s @0, $1, $2, $3, $4, 0x%lx", sm[k].mn, (unsigned long)V(s, st, 5).imm);
            E(s, fmt, 5, d, a, b, c, VR(s, st, 4, PX_R_B32));
            scatter(s, st, 0, d);
            return;
        }
    }
    if (!strcmp(st->name, "trap") && na == 0) {
        E(s, "BPT.TRAP 0x1", 0);
        return;
    }
    /* a 64-bit add to shared memory that gives the old value (nwc's quantisers count with it): no instruction adds 64
       bits there, so read, add, and write if nobody wrote in between, as red.shared.add.u64 below; the value read is
       the result */
    if (na == 3 && (!strcmp(st->name, "atom.shared.add.u64") || !strcmp(st->name, "atom.shared.add.s64")) && !st->guard) {
        const struct px_opnd *a = arg(s, st, 1);
        if (a && a->kind == PX_O_MEM && a->reg >= 0) {
            struct val old = R(newv(s, PX_R_B64)), nw = R(newv(s, PX_R_B64)), p = R(newv(s, PX_R_PRED)), ad = R(newv(s, PX_R_B32));
            struct val x = VR(s, st, 2, PX_R_B64);
            int again = s->o->nlab++;
            struct px_minsn *mi;
            if (a->off)
                E(s, "IADD @0, $1, $2", 3, ad, R(s->rb + a->reg), I((px_u64)a->off & 0xffffffffUL));
            else
                E(s, "MOV @0, $1", 2, ad, R(s->rb + a->reg));
            mi = newi(s);
            mi->label = again;
            E(s, "LDS.64 @0, [$1]", 2, old, ad);
            E(s, "IADD.64 @0, $1, $2", 3, nw, old, x);
            E(s, "ATOMS.CAST.SPIN.64 @0, [$1], $2, $3", 4, p, ad, old, nw);
            mi = E(s, "BRA", 0);
            mi->target = again;
            mi->guard = p.v;
            mi->gneg = 1;
            E(s, "MOV.64 @0, $1", 2, V(s, st, 0), old);
            return;
        }
    }
    /* shared memory updated in place */
    if (na == 2 && !strcmp(op, "red") && has(&o, "shared") && o.n == 4) {
        const struct px_opnd *a = arg(s, st, 0);
        const char *ro = o.w[2];
        char offs[40];
        if (!a || a->kind != PX_O_MEM || a->reg < 0) {
            fail(s, "a shared address that is not a register: not selected yet", st);
            return;
        }
        offs[0] = 0;
        if (a->off)
            sprintf(offs, a->off < 0 ? "-0x%lx" : "+0x%lx", a->off < 0 ? -a->off : a->off);
        if (!strcmp(ro, "add") && (!strcmp(t, "u64") || !strcmp(t, "s64")) && !st->guard) {
            /* (nor 64-bit integers: the same way) */
            struct val old = R(newv(s, PX_R_B64)), nw = R(newv(s, PX_R_B64)), p = R(newv(s, PX_R_PRED)), ad = R(newv(s, PX_R_B32));
            struct val x = VR(s, st, 1, PX_R_B64);
            int again = s->o->nlab++;
            struct px_minsn *mi;
            if (a->off)
                E(s, "IADD @0, $1, $2", 3, ad, R(s->rb + a->reg), I((px_u64)a->off & 0xffffffffUL));
            else
                E(s, "MOV @0, $1", 2, ad, R(s->rb + a->reg));
            mi = newi(s);
            mi->label = again;
            E(s, "LDS.64 @0, [$1]", 2, old, ad);
            E(s, "IADD.64 @0, $1, $2", 3, nw, old, x);
            E(s, "ATOMS.CAST.SPIN.64 @0, [$1], $2, $3", 4, p, ad, old, nw);
            mi = E(s, "BRA", 0);
            mi->target = again;
            mi->guard = p.v;
            mi->gneg = 1;
            return;
        }
        if (!strcmp(ro, "add") && !strcmp(t, "f32") && !st->guard) {
            /* (no instruction adds floats there: read, add, and write if nobody wrote in between) */
            struct val old = R(newv(s, PX_R_B32)), nw = R(newv(s, PX_R_B32)), p = R(newv(s, PX_R_PRED)), ad = R(newv(s, PX_R_B32));
            int again = s->o->nlab++;
            struct px_minsn *mi;
            if (a->off)
                E(s, "IADD @0, $1, $2", 3, ad, R(s->rb + a->reg), I((px_u64)a->off & 0xffffffffUL));
            else
                E(s, "MOV @0, $1", 2, ad, R(s->rb + a->reg));
            mi = newi(s);
            mi->label = again;
            E(s, "LDS @0, [$1]", 2, old, ad);
            E(s, "FADD @0, $1, $2", 3, nw, old, VR(s, st, 1, PX_R_B32));
            E(s, "ATOMS.CAST.SPIN @0, [$1], $2, $3", 4, p, ad, old, nw);
            mi = E(s, "BRA", 0);
            mi->target = again;
            mi->guard = p.v;
            mi->gneg = 1;
            return;
        }
        if (((!strcmp(ro, "max") || !strcmp(ro, "min")) && (!strcmp(t, "u32") || !strcmp(t, "s32"))) ||
            (!strcmp(ro, "add") && (!strcmp(t, "s32") || !strcmp(t, "u32")))) {
            sprintf(fmt, "ATOMS.%s%s RZ, [$1%s], $0", ro[0] == 'm' ? (ro[1] == 'a' ? "MAX" : "MIN") : "ADD", !strcmp(t, "s32") ? ".S32" : "", offs);
            E(s, fmt, 2, VR(s, st, 1, PX_R_B32), R(s->rb + a->reg));
            return;
        }
    }
    if (na == 3 && (!strcmp(st->name, "atom.shared.add.u64") || !strcmp(st->name, "atom.shared.add.s64")) && !st->guard) {
        /* (an add of 64 bits there that gives the old value: read, add, and write if nobody wrote in between - the old
           value is what was read when the write was made. nwc's mxf4tp data gradient, under NWC_PROFILE) */
        const struct px_opnd *a = arg(s, st, 1);
        struct val old, nw, p, ad, x;
        int again;
        struct px_minsn *mi;
        if (!a || a->kind != PX_O_MEM || a->reg < 0) {
            fail(s, "a shared address that is not a register: not selected yet", st);
            return;
        }
        old = R(newv(s, PX_R_B64)), nw = R(newv(s, PX_R_B64)), p = R(newv(s, PX_R_PRED)), ad = R(newv(s, PX_R_B32));
        x = VR(s, st, 2, PX_R_B64);
        again = s->o->nlab++;
        if (a->off)
            E(s, "IADD @0, $1, $2", 3, ad, R(s->rb + a->reg), I((px_u64)a->off & 0xffffffffUL));
        else
            E(s, "MOV @0, $1", 2, ad, R(s->rb + a->reg));
        mi = newi(s);
        mi->label = again;
        E(s, "LDS.64 @0, [$1]", 2, old, ad);
        E(s, "IADD.64 @0, $1, $2", 3, nw, old, x);
        E(s, "ATOMS.CAST.SPIN.64 @0, [$1], $2, $3", 4, p, ad, old, nw);
        mi = E(s, "BRA", 0);
        mi->target = again;
        mi->guard = p.v;
        mi->gneg = 1;
        E(s, "MOV.64 @0, $1", 2, V(s, st, 0), old);
        return;
    }
    if (na == 3 && !strcmp(st->name, "atom.global.add.u64")) {
        const struct px_opnd *a = arg(s, st, 1);
        char offs[40];
        if (!a || a->kind != PX_O_MEM || a->reg < 0) {
            fail(s, "an address that is not a register", st);
            return;
        }
        offs[0] = 0;
        if (a->off)
            sprintf(offs, a->off < 0 ? "-0x%lx" : "+0x%lx", a->off < 0 ? -a->off : a->off);
        s->o->uses_desc = 1;
        sprintf(fmt, "ATOMG.E.ADD.64.STRONG.GPU PT, @0, desc[UR4][$1.64%s], $2", offs);
        E(s, fmt, 3, V(s, st, 0), R(s->rb + a->reg), VR(s, st, 2, PX_R_B64));
        return;
    }
    /* A copy from global to shared memory that the thread does not wait for (cp.async dst, src, bytes [, valid]):
       with the count of valid bytes given, none valid stores zeros (as ptxas -O0 writes it, the three idle
       loads before it too). */
    if (!strcmp(op, "cp") && o.n >= 5 && !strcmp(o.w[1], "async") && (!strcmp(o.w[2], "ca") || !strcmp(o.w[2], "cg")) && (na == 3 || na == 4) &&
        isimm(s, st, 2) && !st->guard) {
        const struct px_opnd *da = arg(s, st, 0), *sa = arg(s, st, 1);
        unsigned long n = (unsigned long)V(s, st, 2).imm;
        const char *sz = n == 4 ? "" : n == 8 ? ".64" : n == 16 ? ".128" : 0, *by = o.w[2][1] == 'g' ? ".BYPASS" : "";
        struct val src = R(newv(s, PX_R_B64)), p = R(newv(s, PX_R_PRED)), tt = R(newv(s, PX_R_B64));
        char doff[40];
        int idle = 1;
        if (!sz || !da || !sa || da->kind != PX_O_MEM || da->reg < 0 || sa->kind != PX_O_MEM || sa->reg < 0) {
            fail(s, "an asynchronous copy of a kind not selected yet", st);
            return;
        }
        /* (the three idle loads go before the first copy of a block only: of the 298 copies in ptxas's cubins of
           ultra's kernels the 110 that follow another one with no label, branch, call or barrier between
           have none, 184 of the other 188 have them. PX_NOCPIDLE1: before every copy) */
        if (!getenv("PX_NOCPIDLE1")) {
            const struct px_stmt *pv;
            for (pv = st - 1; pv >= s->f->st; pv--) {
                if (pv->kind == PX_S_DECL || pv->kind == PX_S_OPEN || pv->kind == PX_S_CLOSE) continue;
                if (pv->kind != PX_S_INSN || pv->guard || !strncmp(pv->name, "bra", 3) || !strncmp(pv->name, "call", 4) || !strncmp(pv->name, "bar", 3) ||
                    !strncmp(pv->name, "ret", 3) || !strncmp(pv->name, "exit", 4) || !strncmp(pv->name, "trap", 4))
                    break;
                if (!strncmp(pv->name, "cp.async.c", 10)) {
                    idle = 0;
                    break;
                }
            }
        }
        doff[0] = 0;
        if (da->off)
            sprintf(doff, da->off < 0 ? "-0x%lx" : "+0x%lx", da->off < 0 ? -da->off : da->off);
        s->o->uses_desc = 1;
        E(s, "IADD.64 @0, $1, $2", 3, src, R(s->rb + sa->reg), I((px_u64)sa->off));
        /* (the count is all or nothing by a predicate, "selp n, 0, p" right before: the predicate itself
           says whether the bytes are valid, as ptxas has it; PX_NOCPSEL: the general way) */
        /* (the count is the number of bytes itself, "cp.async ..., 16, 16", as 64 of ultra's 167 copies have
           it: all are valid, the copy is the plain one; PX_NOCPALL: the general way, seven instructions more) */
        if (na == 4 && isimm(s, st, 3) && V(s, st, 3).imm == n && !getenv("PX_NOCPALL"))
            na = 3;
        if (na == 4 && st > s->f->st && !getenv("PX_NOCPSEL")) {
            const struct px_stmt *pv = st - 1;
            const struct px_opnd *c = arg(s, st, 3), *q0, *q1, *q2, *q3;
            if (pv->kind == PX_S_INSN && !pv->guard && !strcmp(pv->name, "selp.b32") && pv->nop == 4 && c && c->kind == PX_O_REG) {
                q0 = &s->f->op[pv->op0], q1 = q0 + 1, q2 = q0 + 2, q3 = q0 + 3;
                if (q0->kind == PX_O_REG && q0->reg == c->reg && q1->kind == PX_O_IMM && q1->v == n && q2->kind == PX_O_IMM && q2->v == 0 &&
                    q3->kind == PX_O_REG && !q3->neg) {
                    if (idle) {
                        E(s, "@!PT LDS RZ, [RZ]", 0);
                        E(s, "@!PT LDS RZ, [RZ]", 0);
                        E(s, "@!PT LDS RZ, [RZ]", 0);
                    }
                    sprintf(fmt, "LDGSTS.E%s%s.ZFILL [$0%s], desc[UR4][$1.64], $2", by, sz, doff);
                    E(s, fmt, 3, R(s->rb + da->reg), src, R(s->rb + q3->reg));
                    return;
                }
            }
        }
        /* (the count was made by "selp n, 0, p" further back in the block - mcc shares one among the copies of a
           tile, 20 of the 36 in ultra's wg_k: it is n or 0, so that it is not 0 says the bytes are valid; one
           ISETP for the five instructions of the general way. PX_NOCPSEL2) */
        if (na == 4 && !getenv("PX_NOCPSEL2")) {
            const struct px_opnd *c = arg(s, st, 3), *q0;
            const struct px_stmt *pv;
            int ok = 0;
            for (pv = st - 1; c && c->kind == PX_O_REG && pv >= s->f->st; pv--) {
                if (pv->kind == PX_S_DECL) continue;
                if (pv->kind != PX_S_INSN || pv->guard || !strncmp(pv->name, "call", 4) || pv->nop < 1) break;
                q0 = &s->f->op[pv->op0];
                if (q0->kind == PX_O_VEC) break;
                if (q0->kind != PX_O_REG || q0->reg != c->reg) continue;
                ok = !strcmp(pv->name, "selp.b32") && pv->nop == 4 && q0[1].kind == PX_O_IMM && q0[1].v == n && q0[2].kind == PX_O_IMM && q0[2].v == 0;
                break;
            }
            if (ok) {
                E(s, "ISETP.NE.U32.AND @0, PT, $1, RZ, PT", 2, p, VR(s, st, 3, PX_R_B32));
                if (idle) {
                    E(s, "@!PT LDS RZ, [RZ]", 0);
                    E(s, "@!PT LDS RZ, [RZ]", 0);
                    E(s, "@!PT LDS RZ, [RZ]", 0);
                }
                sprintf(fmt, "LDGSTS.E%s%s.ZFILL [$0%s], desc[UR4][$1.64], $2", by, sz, doff);
                E(s, fmt, 3, R(s->rb + da->reg), src, p);
                return;
            }
        }
        if (na == 4) {
            struct val v = VR(s, st, 3, PX_R_B32);
            E(s, "ISETP.EQ.U32.AND @0, PT, $1, RZ, PT", 2, p, v);
            sprintf(fmt, "IADD @0, -$1, 0x%lx", n);
            E(s, fmt, 2, tt, v);
            sprintf(fmt, "LOP3.LUT @0, $0, 0x%lx, RZ, 0xc0, !PT", n - 1);
            E(s, fmt, 1, tt);
            E(s, "MOV @0h, RZ", 1, tt);
            E(s, "IADD.64 @0, $0, $1", 2, src, tt);
        }
        if (idle) {
            E(s, "@!PT LDS RZ, [RZ]", 0);
            E(s, "@!PT LDS RZ, [RZ]", 0);
            E(s, "@!PT LDS RZ, [RZ]", 0);
        }
        if (na == 4) {
            sprintf(fmt, "LDGSTS.E%s%s.ZFILL [$0%s], desc[UR4][$1.64], !$2", by, sz, doff);
            E(s, fmt, 3, R(s->rb + da->reg), src, p);
        } else {
            sprintf(fmt, "LDGSTS.E%s%s [$0%s], desc[UR4][$1.64]", by, sz, doff);
            E(s, fmt, 2, R(s->rb + da->reg), src);
        }
        return;
    }
    /* 16-bit members stored to shared memory: packed two to a word */
    if (!strcmp(op, "st") && has(&o, "shared") && (has(&o, "v2") || has(&o, "v4")) && (!strcmp(t, "u16") || !strcmp(t, "b16")) && na == 2) {
        const struct px_opnd *a = arg(s, st, 0), *vec = arg(s, st, 1);
        int n = has(&o, "v4") ? 4 : 2, k;
        struct val w = R(newv(s, PX_R_B64));
        char offs[40];
        if (!a || a->kind != PX_O_MEM || a->reg < 0 || !vec || vec->kind != PX_O_VEC || vec->n != n) {
            fail(s, "a vector store of a kind not selected yet", st);
            return;
        }
        for (k = 1; k <= n; k++)
            if (vec[k].kind != PX_O_REG) {
                fail(s, "a vector with a member that is not a register", st);
                return;
            }
        offs[0] = 0;
        if (a->off)
            sprintf(offs, a->off < 0 ? "-0x%lx" : "+0x%lx", a->off < 0 ? -a->off : a->off);
        E(s, "PRMT @0, $1, 0x5410, $2", 3, w, R(s->rb + vec[1].reg), R(s->rb + vec[2].reg));
        if (n == 4)
            E(s, "PRMT @0h, $1, 0x5410, $2", 3, w, R(s->rb + vec[3].reg), R(s->rb + vec[4].reg));
        sprintf(fmt, n == 4 ? "STS.64 [$1%s], $0" : "STS [$1%s], $0", offs);
        E(s, fmt, 2, w, R(s->rb + a->reg));
        return;
    }
    /* vectors: loads into, and stores from, registers that follow each other */
    if ((!strcmp(op, "ld") || !strcmp(op, "st") || !strcmp(op, "ldmatrix")) && (has(&o, "v2") || has(&o, "v4") || op[2] == 'm') && na == 2) {
        int ld = op[0] == 'l', mat = op[2] == 'm', w64 = !mat && is64(t) && has(&o, "v2");
        /* (ldmatrix .x2: two matrices into a pair, LDSM.16.M88.2 - ultra's 32-wide dgrad and wgrad kernels
           load their b fragments so, and the whole kernel went to ptxas) */
        int mat2 = mat && (!strcmp(st->name, "ldmatrix.sync.aligned.m8n8.x2.shared.b16") || !strcmp(st->name, "ldmatrix.sync.aligned.m8n8.x2.trans.shared.b16"));
        int n4 = (mat && !mat2) || has(&o, "v4") || w64, shared = has(&o, "shared"), k;
        const struct px_opnd *a = arg(s, st, ld ? 1 : 0), *vec = arg(s, st, ld ? 0 : 1);
        struct val q = R(newv(s, n4 ? PX_R_B128 : PX_R_B64));
        static const char *const out4[] = {"MOV @0, $1", "MOV @0, $1x", "MOV @0, $1y", "MOV @0, $1z"};
        static const char *const in4[] = {"MOV ^0, $1", "MOV @0x, $1", "MOV @0y, $1", "MOV @0z, $1"};
        char offs[40];
        if (mat && a && a->kind == PX_O_MEM && a->reg >= 0 && vec && vec->kind == PX_O_VEC && vec->n == 1 && vec[1].kind == PX_O_REG &&
            (!strcmp(st->name, "ldmatrix.sync.aligned.m8n8.x1.shared.b16") || !strcmp(st->name, "ldmatrix.sync.aligned.m8n8.x1.trans.shared.b16"))) {
            /* (ldmatrix .x1: one matrix into one register) */
            offs[0] = 0;
            if (a->off)
                sprintf(offs, a->off < 0 ? "-0x%lx" : "+0x%lx", a->off < 0 ? -a->off : a->off);
            sprintf(fmt, "LDSM.16.%s @0, [$1%s]", has(&o, "trans") ? "MT88" : "M88", offs);
            E(s, fmt, 2, R(s->rb + vec[1].reg), R(s->rb + a->reg));
            return;
        }
        if (!mat && a && a->kind == PX_O_MEM && a->reg >= 0 && vec && vec->kind == PX_O_VEC && vec->n <= 4 &&
            (!strcmp(t, "u8") || !strcmp(t, "s8") || !strcmp(t, "u16") || !strcmp(t, "s16") || !strcmp(t, "b8") || !strcmp(t, "b16"))) {
            /* members smaller than a register: one load or store each (loads into registers of their own
               first: the address may be one of the vector's) */
            long esz = strstr(t, "16") ? 2 : 1;
            struct val tmp[4];
            for (k = 0; k < vec->n; k++)
                if (vec[k + 1].kind != PX_O_REG) {
                    fail(s, "a vector with a member that is not a register", st);
                    return;
                }
            if (!shared)
                s->o->uses_desc = 1;
            for (k = 0; k < vec->n; k++) {
                long eo = a->off + k * esz;
                char eoffs[40];
                eoffs[0] = 0;
                if (eo)
                    sprintf(eoffs, eo < 0 ? "-0x%lx" : "+0x%lx", eo < 0 ? -eo : eo);
                if (shared)
                    sprintf(fmt, ld ? "LDS%s @0, [$1%s]" : "STS%s [$1%s], $0", sfx_ld(t), eoffs);
                else
                    sprintf(fmt, ld ? "LD%s.E%s%s @0, desc[UR4][$1.64%s]" : "ST%s.E%s%s desc[UR4][$1.64%s], $0", has(&o, "global") ? "G" : "", sfx_ld(t),
                            ld && has(&o, "global") ? nc_sfx(st) : "", eoffs);
                tmp[k] = ld ? R(newv(s, PX_R_B32)) : R(s->rb + vec[k + 1].reg);
                E(s, fmt, 2, tmp[k], R(s->rb + a->reg));
            }
            for (k = 0; ld && k < vec->n; k++)
                E(s, "MOV @0, $1", 2, R(s->rb + vec[k + 1].reg), tmp[k]);
            return;
        }
        if (!a || a->kind != PX_O_MEM || a->reg < 0 || !vec || vec->kind != PX_O_VEC || vec->n != (w64 ? 2 : n4 ? 4 : 2) ||
            (mat && !mat2 && strcmp(st->name, "ldmatrix.sync.aligned.m8n8.x4.shared.b16") && strcmp(st->name, "ldmatrix.sync.aligned.m8n8.x4.trans.shared.b16")) ||
            (!mat && !w64 && strcmp(t, "b32") && strcmp(t, "f32") && strcmp(t, "u32") && strcmp(t, "s32"))) {
            fail(s, "a vector load or store of a kind not selected yet", st);
            return;
        }
        for (k = 1; k <= vec->n; k++)
            if (vec[k].kind != PX_O_REG) {
                fail(s, "a vector with a member that is not a register", st);
                return;
            }
        offs[0] = 0;
        if (a->off)
            sprintf(offs, a->off < 0 ? "-0x%lx" : "+0x%lx", a->off < 0 ? -a->off : a->off);
        if (!shared)
            s->o->uses_desc = 1;
        k = w64 ? -1 : packof(s, vec);
        if (k >= 0) {
            /* (the vector is a pack: loaded into it, stored from it, as it stands) */
            q = R(s->o->pack[k].v[0]);
            q.pack = k + 1;
        } else if (!ld && w64) {
            /* (two 64-bit values in the four registers) */
            E(s, "MOV ^0, $1", 2, q, R(s->rb + vec[1].reg));
            E(s, "MOV @0x, $1h", 2, q, R(s->rb + vec[1].reg));
            E(s, "MOV @0y, $1", 2, q, R(s->rb + vec[2].reg));
            E(s, "MOV @0z, $1h", 2, q, R(s->rb + vec[2].reg));
        } else if (!ld)
            for (k = 0; k < vec->n; k++)
                E(s, n4 ? in4[k] : k ? "MOV @0h, $1" : "MOV ^0, $1", 2, q, R(s->rb + vec[k + 1].reg));
        if (mat)
            sprintf(fmt, "LDSM.16.%s.%d @0, [$1%s]", has(&o, "trans") ? "MT88" : "M88", mat2 ? 2 : 4, offs);
        else if (shared)
            sprintf(fmt, ld ? "LDS%s @0, [$1%s]" : "STS%s [$1%s], $0", n4 ? ".128" : ".64", offs);
        else
            sprintf(fmt, ld ? "LD%s.E%s%s @0, desc[UR4][$1.64%s]" : "ST%s.E%s%s desc[UR4][$1.64%s], $0", has(&o, "global") ? "G" : "", n4 ? ".128" : ".64",
                    ld && has(&o, "global") ? nc_sfx(st) : "", offs);
        E(s, fmt, 2, q, R(s->rb + a->reg));
        if (q.pack)
            return;
        if (ld && w64) {
            E(s, "MOV ^0, $1", 2, R(s->rb + vec[1].reg), q);
            E(s, "MOV @0h, $1x", 2, R(s->rb + vec[1].reg), q);
            E(s, "MOV ^0, $1y", 2, R(s->rb + vec[2].reg), q);
            E(s, "MOV @0h, $1z", 2, R(s->rb + vec[2].reg), q);
        } else if (ld)
            for (k = 0; k < vec->n; k++)
                E(s, n4 ? out4[k] : k ? "MOV @0, $1h" : "MOV @0, $1", 2, R(s->rb + vec[k + 1].reg), q);
        return;
    }
    fail(s, "not selected yet", st);
}

/* the statements of s->f */
static void body(struct is *s)
{
    const struct px_func *f = s->f;
    int i, *fuse0 = s->fuse, *pkof0 = s->pkof, *mshl0 = s->mshl, nb_body = s->nbind;
    s->fuse = fusion(f);
    s->mshl = mshl_plan(f);
    packs(s);
    for (i = 0; i < f->nst && !s->bad; i++) {
        const struct px_stmt *st = &f->st[i];
        int first = s->o->ni, rb = s->rb;
        if (st->kind == PX_S_LABEL) {
            /* the label goes to the next instruction */
            struct px_minsn *mi = newi(s);
            mi->label = s->lb + i;
            mi->text[0] = 0; /* (a place only) */
            continue;
        }
        if (st->kind == PX_S_DECL) {
            const char *nm;
            size_t nl = 0;
            long sz = param_decl(st->name, &nm, &nl);
            int j;
            /* (the name declared again in this body, for another call - nwc's fp8 kernels have thousands of
               "{ .param .b64 param0; ... call nwc_ld8 }": its place again where it is large enough; the last
               one counts, as before) */
            for (j = s->nbind - 1; sz && j >= nb_body; j--)
                if (s->bind[j].sz && strlen(s->bind[j].name) == nl && !memcmp(s->bind[j].name, nm, nl))
                    break;
            if (sz && j >= nb_body) {
                long al = sz >= 8 ? 8 : 4;
                if (s->bind[j].sz < sz || s->bind[j].off % al) {
                    s->top = (s->top + al - 1) / al * al;
                    s->bind[j].off = s->top;
                    s->bind[j].sz = sz;
                    s->top += (sz + 3) / 4 * 4;
                }
                /* (the last one counts: it goes to the end) */
                if (j != s->nbind - 1) {
                    struct bind b = s->bind[j];
                    memmove(&s->bind[j], &s->bind[j + 1], (size_t)(s->nbind - 1 - j) * sizeof b);
                    s->bind[s->nbind - 1] = b;
                }
                continue;
            }
            if (sz && s->nbind >= PX_NBIND) {
                fail(s, "too many parameter variables alive", st);
                return;
            }
            if (sz) {
                /* (the name may be declared again further on, for another call: the last one counts) */
                long al = sz >= 8 ? 8 : 4;
                char *copy = (char *)malloc(nl + 1);
                memcpy(copy, nm, nl);
                copy[nl] = 0;
                s->top = (s->top + al - 1) / al * al;
                s->bind[s->nbind].name = copy; /* (kept until the module goes: small) */
                s->bind[s->nbind].sz = sz;
                s->bind[s->nbind++].off = s->top;
                s->top += (sz + 3) / 4 * 4;
            }
            continue;
        }
        if (st->kind != PX_S_INSN)
            continue;
        s->surveyed = 0;
        s->tmp0 = s->o->nv;
        {
            /* An address "[reg+off]" whose offset the instruction has no room for (24 bits with their sign:
               "ld.global.u8 %r5, [%rd12+268435456]", a constant index folded into the address, was refused by
               the assembler): the sum goes into a register of its own first, as ptxas has it. */
            struct px_opnd *far[4], was[4];
            int nfar = 0, k;
            for (k = 0; k < st->nop && nfar < 4; k++) {
                struct px_opnd *q = (struct px_opnd *)&s->f->op[st->op0 + k];
                if (q->kind == PX_O_MEM && q->reg >= 0 && (q->off > 0x7fffffl || q->off < -0x800000l)) {
                    int w64 = s->o->vkind[s->rb + q->reg] == PX_R_B64, nv = newv(s, w64 ? PX_R_B64 : PX_R_B32);
                    E(s, w64 ? "IADD.64 @0, $1, $2" : "IADD @0, $1, $2", 3, R(nv), R(s->rb + q->reg), I((px_u64)q->off));
                    far[nfar] = q;
                    was[nfar++] = *q;
                    q->reg = nv - s->rb;
                    q->off = 0;
                }
            }
            sel(s, st);
            for (k = 0; k < nfar; k++)
                *far[k] = was[k];
        }
        if (s->surveyed)
            continue;
        if (st->guard) {
            /* Of the statement's instructions, those run under the guard that write a register of the PTX,
               write nothing (a store), or touch memory; what only computes into our own temporaries runs
               always (its results are read by the guarded ones alone). */
            int k, bad = 0, g = rb + st->greg;
            for (k = first; k < s->o->ni && !bad; k++) {
                struct px_minsn *mi = &s->o->i[k];
                int q, own = 0, ndef = 0;
                if (s->o->ni - first > 1 && (mi->guard >= 0 || mi->target >= 0 || mi->label >= 0))
                    bad = 1;
                for (q = 0; q < mi->nop; q++)
                    if (mi->op[q].def) {
                        ndef++;
                        own |= mi->op[q].v < s->tmp0;
                        if (mi->op[q].v == g && k != s->o->ni - 1)
                            bad = 1;
                    }
                if (own || !ndef || !strncmp(mi->text, "LD", 2) || !strncmp(mi->text, "ST", 2) || !strncmp(mi->text, "RED", 3) ||
                    !strncmp(mi->text, "ATOM", 4)) {
                    mi->guard = g;
                    mi->gneg = (unsigned char)(st->guard < 0);
                }
            }
            if (bad) {
                fail(s, "a guard on a statement with branches or guards of its own: not selected yet", st);
                if (s->surveyed)
                    continue;
                break;
            }
        }
        for (; first < s->o->ni; first++)
            s->o->i[first].stmt = i;
    }
    free(s->fuse);
    s->fuse = fuse0;
    free(s->mshl);
    s->mshl = mshl0;
    free(s->pkof);
    s->pkof = pkof0;
}


/* ---- after selection: copies, repeats and what is not read ----
 *
 * The statements are selected one by one, so the instructions carry what a statement's shape asked for and
 * the function did not: a 64-bit address whose upper half nothing reads, a value moved to a register that
 * is read once, the same sum twice in a block. Three things are done here, over the virtual registers
 * (PX_NOOPT: none of them):
 *   - within a block, a read of a register that a MOV filled from another reads that other one, while
 *     neither is written again;
 *   - within a block, an instruction that repeats an earlier one - the same text and the same registers
 *     read, none of them nor the earlier result written since - becomes a MOV of the earlier result;
 *   - an instruction all of whose results are read by nobody goes (liveness over the function, of each 32
 *     bits of a register by itself).
 * Only instructions that are known to do nothing but compute their results from the registers named, each
 * name one register of 32 bits, are rewritten or removed (plain()); any other reads the whole of what it
 * names. */

static int cl_width(int kind)
{
    return kind == PX_R_B128 ? 4 : kind == PX_R_B64 || kind == PX_R_F64 ? 2 : 1;
}

/* An instruction that only computes, and whose every register name is one 32-bit register (or a predicate). */
static int plain_wide; /* (set: the ones of 64 bits and the wide products too) */
static signed char byl[26][16];
static int byl_made;
static int plain(const struct px_minsn *mi)
{
    static const char *const ok[] = {"MOV", "SEL", "LOP3", "IADD", "SHF", "IMAD", "PRMT", "LEA", "ISETP", "FSETP", "FADD", "FMUL", "FFMA",
                                     "FSEL", "FMNMX", "VIMNMX", "IABS", "POPC", "BREV", "FLO", "PLOP3", "I2FP", "HADD2", "HMUL2", "HFMA2", "F2FP",
                                     "F2F", "F2I", "I2F", "FRND", "MUFU", 0};
    char m[40];
    int k, n = 0;
    const char *p = mi->text;
    if (!*p || mi->target >= 0 || mi->nop > 9)
        return 0;
    while (*p && *p != ' ' && n < 39)
        m[n++] = *p++;
    m[n] = 0;
    /* (the mnemonic first - it turns most away - then one pass over the text: a '%', a '[', or a uniform register:
       what reads a uniform register reads what the text does not show the writer of: MOV R, UR79 after each REDUX
       is another value each time. plain() runs for every instruction in every pass: its strchr, strstr and strcmp
       were 5% of own SASS's time) */
    for (k = 0; m[k] && m[k] != '.'; k++)
        ;
    /* (the names by their first letter, each list ending in -1: the strncmp over the whole list was 2% of own SASS's
       time) */
    if (!byl_made) {
        int c_, f_[26];
        memset(f_, 0, sizeof f_);
        for (n = 0; ok[n]; n++) {
            c_ = ok[n][0] - 'A';
            byl[c_][f_[c_]++] = (signed char)n;
        }
        for (c_ = 0; c_ < 26; c_++)
            byl[c_][f_[c_]] = -1;
        byl_made = 1;
    }
    if (m[0] < 'A' || m[0] > 'Z')
        return 0;
    for (n = 0; byl[m[0] - 'A'][n] >= 0; n++) {
        const char *w_ = ok[byl[m[0] - 'A'][n]];
        int x_;
        for (x_ = 0; x_ < k && w_[x_] == m[x_]; x_++)
            ;
        if (x_ == k && !w_[k])
            break;
    }
    if (byl[m[0] - 'A'][n] < 0)
        return 0;
    /* (strpbrk, not a loop of three tests on every character) */
    for (p = mi->text; (p = strpbrk(p, "%[U")) != 0; p++)
        if (*p != 'U' || (p[1] == 'R' && p[2] >= '0' && p[2] <= '9'))
            return 0;
    if (!plain_wide && (strstr(m, "WIDE") || (strstr(m, "64") && strncmp(m, "SHF.", 4))))
        return 0;
    return 1;
}

struct cl {
    struct px_mfunc *o;
    int *ub;     /* of each virtual register: its first unit (a unit: 32 bits of a register, or a predicate) */
    int nu, w;
};

static int cl_unit(const struct cl *c, const struct px_mop *q)
{
    int wd = cl_width(c->o->vkind[q->v]);
    return c->ub[q->v] + (q->half < wd ? q->half : 0);
}

/* Is register operand k of an instruction read (a use), and is it written: 0 no, 1 written, 2 written and
   what was there is gone for certain. u0 ... u0 + n - 1: the units. */
static void cl_op(const struct cl *c, const struct px_minsn *mi, int pl, int k, int *u0, int *n, int *use, int *def)
{
    const struct px_mop *q = &mi->op[k];
    int wd = cl_width(c->o->vkind[q->v]);
    if (pl) {
        *u0 = cl_unit(c, q);
        *n = 1;
        *use = !q->def;
        *def = !q->def ? 0 : mi->guard < 0 ? 2 : 1;
        return;
    }
    *u0 = c->ub[q->v];
    *n = wd;
    *use = !q->def;
    *def = !q->def ? 0 : (mi->guard < 0 && q->def != 3 && !q->half && (wd == 1 || strncmp(mi->text, "MOV \1", 5))) ? 2 : 1;
}

/* Instruction i goes. Where it was the first write of a register written by parts, the next instruction of
   the block that names the register is the first now, if that is a write. */
static void cl_begin(struct px_mfunc *o, const int *blk, int i, int ni)
{
    int k, j, q;
    for (k = 0; k < o->i[i].nop; k++)
        if (o->i[i].op[k].def == 2) {
            int v = o->i[i].op[k].v, found = 0;
            for (j = i + 1; j < ni && blk[j] == blk[i] && !found; j++)
                for (q = 0; q < o->i[j].nop && !found; q++)
                    if (o->i[j].op[q].v == v) {
                        int r, reads = o->i[j].guard >= 0;
                        for (r = 0; r < o->i[j].nop; r++)
                            if (o->i[j].op[r].v == v && !o->i[j].op[r].def)
                                reads = 1;
                        if (!reads && o->i[j].op[q].def)
                            o->i[j].op[q].def = 2;
                        found = 1;
                    }
        }
}

/* A loop of one block that counts a register from a constant by a constant to a constant runs as that many
   copies of its body one after the other, without the test and the branch (PX_NOUNROLL: as a loop): what
   the body computes from what does not change is then computed once (the copies are one block), and no
   branch waits. The loop is: a label that only its own last instruction and at most one branch without a
   guard name, that branch standing right after MOV c, <first>, or that MOV right before the label; ...;
   IADD c, c, <step>; ISETP.LT.AND p, PT, c, <end>, PT; @p BRA label - with c written nowhere else. 16 times
   at most, 1024 instructions at most (PX_UNROLLMAX). */
static int cl_imm(const char *p, long *v)
{
    char *e;
    if (p[0] != '0' || p[1] != 'x')
        return 0;
    *v = strtol(p + 2, &e, 16);
    return e > p + 2 ? (int)(e - p) : 0;
}

static void cl_unroll(struct px_mfunc *o)
{
    int nv = o->nv, i, j, k, h, again;
    int *ndef, *refs;
    long lim = getenv("PX_UNROLLMAX") ? atol(getenv("PX_UNROLLMAX")) : 1024;
    if (getenv("PX_NOUNROLL") || o->ni < 4)
        return;
    ndef = (int *)calloc((size_t)nv + 1, sizeof(int));
    for (i = 0; i < o->ni; i++)
        for (k = 0; k < o->i[i].nop; k++)
            if (o->i[i].op[k].def)
                ndef[o->i[i].op[k].v]++;
    do {
        int ni = o->ni;
        again = 0;
        refs = (int *)calloc((size_t)o->nlab + 1, sizeof(int));
        for (i = 0; i < ni; i++)
            if (o->i[i].target >= 0 && o->i[i].target < o->nlab)
                refs[o->i[i].target]++;
        for (h = 1; h < ni && !again; h++) {
            int L = o->i[h].label, t, c, ent = -1, n, len;
            long first, step, end, x;
            const struct px_minsn *br, *cm, *ad, *mv;
            char want[40];
            if (L < 0 || L >= o->nlab || o->i[h].text[0])
                continue;
            for (t = h + 1; t < ni; t++)
                if (o->i[t].label >= 0 || o->i[t].target >= 0 || o->i[t].fall || !strcmp(o->i[t].text, "EXIT"))
                    break;
            if (t >= ni || t < h + 4)
                continue;
            br = &o->i[t], cm = &o->i[t - 1], ad = &o->i[t - 2];
            if (strcmp(br->text, "BRA") || br->target != L || br->guard < 0 || br->gneg || br->fall || br->label >= 0)
                continue;
            if (cm->nop != 2 || cm->guard >= 0 || !cm->op[0].def || cm->op[0].v != br->guard || cm->op[1].def || cm->op[1].half ||
                strncmp(cm->text, "ISETP.LT.AND \1" "0, PT, \1" "1, ", 25) || !(k = cl_imm(cm->text + 25, &end)) || strcmp(cm->text + 25 + k, ", PT"))
                continue;
            c = cm->op[1].v;
            if (o->vkind[c] != PX_R_B32 || ndef[c] != 2 || end > 0x7fffffffl)
                continue;
            if (ad->nop != 2 || ad->guard >= 0 || ad->op[0].def != 1 || ad->op[0].v != c || ad->op[1].v != c || ad->op[1].def || ad->op[0].half || ad->op[1].half ||
                strncmp(ad->text, "IADD \1" "0, \1" "1, ", 13) || !(k = cl_imm(ad->text + 13, &step)) || ad->text[13 + k] || step < 1 || step > 0x10000)
                continue;
            for (j = h + 1; j < t - 2; j++)
                for (k = 0; k < o->i[j].nop; k++)
                    if (o->i[j].op[k].def && o->i[j].op[k].v == c)
                        break;
            /* (the other write of c is outside then: ndef is 2) */
            /* how it is entered */
            if (refs[L] == 1) {
                const struct px_minsn *pm = &o->i[h - 1];
                if (pm->target >= 0 || pm->fall || !strcmp(pm->text, "EXIT"))
                    continue;
                ent = h - 1;
            } else if (refs[L] == 2) {
                const struct px_minsn *pm = &o->i[h - 1];
                if (!((pm->target >= 0 && pm->guard < 0 && !pm->fall) || (!strcmp(pm->text, "EXIT") && pm->guard < 0)))
                    continue;
                for (j = 1; j < ni; j++)
                    if (j != t && o->i[j].target == L)
                        break;
                if (j >= ni || strcmp(o->i[j].text, "BRA") || o->i[j].guard >= 0 || o->i[j].fall || o->i[j].label >= 0)
                    continue;
                ent = j - 1;
            } else
                continue;
            mv = &o->i[ent];
            sprintf(want, "MOV \1" "0, ");
            if (mv->nop != 1 || mv->guard >= 0 || mv->op[0].def != 1 || mv->op[0].v != c || mv->op[0].half || strncmp(mv->text, want, 8) ||
                !(k = cl_imm(mv->text + 8, &first)) || mv->text[8 + k] || first > 0x7fffffffl)
                continue;
            n = 0;
            x = first;
            do {
                n++;
                x += step;
            } while (x < end && n <= 16);
            len = t - 2 - (h + 1); /* (the body without the count) */
            if (n > 16 || (long)n * (len + 1) > lim)
                continue;
            {
                struct px_minsn *nw = (struct px_minsn *)malloc((size_t)(ni + n * (len + 1) + 2) * sizeof *nw);
                int n2 = 0, r;
                for (j = 0; j <= h; j++)
                    nw[n2++] = o->i[j];
                for (r = 0; r < n; r++)
                    for (j = h + 1; j <= t - 2; j++)
                        nw[n2++] = o->i[j];
                nw[n2++] = o->i[t - 1]; /* (the predicate as the last test leaves it) */
                for (j = t + 1; j < ni; j++)
                    nw[n2++] = o->i[j];
                if (getenv("PX_UNROLLLOG"))
                    fprintf(stderr, "unroll: the loop at %d (statement %d), %d instructions, %d times\n", h, o->i[h].stmt, len + 3, n);
                ndef[c] = 1 + n; /* (not one of these again) */
                for (j = h + 1; j < t - 2; j++)
                    for (k = 0; k < o->i[j].nop; k++)
                        if (o->i[j].op[k].def)
                            ndef[o->i[j].op[k].v] += n - 1;
                free(o->i);
                o->i = nw;
                o->ni = n2;
                again = 1;
            }
        }
        free(refs);
    } while (again);
    free(ndef);
}

/* A loop of one block that loads from global memory and counts a register by a constant up to a bound not known
   here (a grid-stride loop: "for (i = start; i < n; i += stride)") runs its body four times at once while four
   more turns remain, the loads of the four first and what waits for them after (ptxas does the same; without it
   each turn's load waited for the one before: a warp had one load on its way, and nwc's reductions over 16M
   values took 1.5 times ptxas's time). Then the loop as it was, for the rest:

       P:  t = c + 3 step; q = t < e; @!q BRA L        (fewer than four: the loop as it was)
       U:  the four bodies: of each the part that does not wait for a load, then of each the rest
           t = c + 3 step; q = t < e; @q BRA U
           p = c < e; @!p BRA X
       L:  the loop as it was
       X:

   The values the body writes before it reads them have registers of their own in the first three bodies (the
   fourth keeps the loop's, which what follows the loop reads); what is carried from one turn to the next keeps
   its register, and nothing that waits for a load may write what the parts moved in front of it read. Only
   loops with no stores, no barriers and nothing but arithmetic and loads; of 160 instructions at most.
   PX_NOUNROLL4; PX_UNROLL4LOG. */
static int u4_load(const char *t)
{
    return (!strncmp(t, "LDG", 3) && strncmp(t, "LDGSTS", 6) && strncmp(t, "LDGDEPBAR", 9)) || !strncmp(t, "LD.", 3) || !strncmp(t, "LD ", 3);
}

static int u4_ok(const struct px_minsn *mi)
{
    const char *t = mi->text;
    int k;
    if (mi->label >= 0 || mi->target >= 0 || mi->fall)
        return 0;
    if (u4_load(t) || !strncmp(t, "LDS", 3) || !strncmp(t, "LDC", 3)) {
        if (!strncmp(t, "LDSM", 4) || strchr(t, '%'))
            return 0;
        return 1;
    }
    if (t[0] == 'U' || !strncmp(t, "R2UR", 4) || !strncmp(t, "S2UR", 4))
        return 0;
    plain_wide = 1;
    k = plain(mi);
    plain_wide = 0;
    return k;
}

/* A 64-bit comparison (ISETP.*.S64 / U64, no .EX): it writes a predicate only, so it goes when nothing reads that - the
   comparisons the and-fold leaves behind it (plain() leaves the 64-bit forms out of cleanup) */
static int cl_cmp64(const struct px_minsn *mi)
{
    return !strncmp(mi->text, "ISETP.", 6) && (strstr(mi->text, "S64.AND") || strstr(mi->text, "U64.AND")) && !strstr(mi->text, ".EX") &&
           mi->target < 0 && mi->nop >= 2 && mi->op[0].def == 1;
}

static void cl_unroll4(struct px_mfunc *o)
{
    int i, j, k, h, done = 0;
    unsigned char *pk;
    if (getenv("PX_NOUNROLL4") || px_isel_safe || o->ni < 6)
        return;
    pk = (unsigned char *)calloc((size_t)o->nv + 1, 1);
    for (i = 0; i < o->npack; i++) {
        pk[o->pack[i].g] = 1;
        for (k = 0; k < o->pack[i].n; k++)
            pk[o->pack[i].v[k]] = 1;
    }
    for (h = 1; h < o->ni && done < 8; h++) {
        int ni = o->ni, nv0 = o->nv, L = o->i[h].label, t, n, c, e, inc, nld = 0, bad = 0, ch, npre = 0, kk;
        long step;
        char *ep;
        const struct px_minsn *br, *cm;
        int *ren, *fr, *map;
        unsigned char *post, *taint, *carw, *carr;
        struct px_minsn *nw, *mi;
        int n2, L1, L2, LX, tv, qv, newx, cv[5], rr;
        if (L < 0 || o->i[h].text[0])
            continue;
        for (t = h + 1; t < ni; t++)
            if (o->i[t].label >= 0 || o->i[t].target >= 0 || o->i[t].fall || !strcmp(o->i[t].text, "EXIT"))
                break;
        if (t >= ni || t < h + 4 || t - h > 160)
            continue;
        br = &o->i[t], cm = &o->i[t - 1];
        if (strcmp(br->text, "BRA") || br->target != L || br->guard < 0 || br->gneg || br->fall || br->label >= 0)
            continue;
        if (cm->guard >= 0 || cm->nop < 2 || cm->nop > 3 || !cm->op[0].def || cm->op[0].v != br->guard || cm->op[1].def || cm->op[1].half ||
            (cm->nop == 3 && (cm->op[2].def || cm->op[2].half)) || strncmp(cm->text, "ISETP.LT", 8) || strncmp(cm->text + strlen(cm->text) - 4, ", PT", 4))
            continue;
        c = cm->op[1].v;
        e = cm->nop == 3 ? cm->op[2].v : -1;
        if (strncmp(strchr(cm->text, ' '), " \1" "0, PT, \1" "1, ", 12) || o->vkind[c] == PX_R_PRED || pk[c])
            continue;
        /* the count: one write of c in the body, IADD c, c, step */
        inc = -1;
        for (j = h + 1; j < t - 1 && !bad; j++) {
            mi = &o->i[j];
            if (!u4_ok(mi))
                bad = 1;
            nld += u4_load(mi->text);
            for (k = 0; k < mi->nop; k++) {
                if (pk[mi->op[k].v])
                    bad = 1;
                if (mi->op[k].def && mi->op[k].v == c) {
                    if (inc >= 0)
                        bad = 1;
                    inc = j;
                }
                /* (the bound: written in the body only by numbers) */
                if (mi->op[k].def && mi->op[k].v == e && (strncmp(mi->text, "MOV ", 4) || mi->nop != 1 || mi->guard >= 0))
                    bad = 1;
            }
            if (mi->guard >= 0 && pk[mi->guard])
                bad = 1;
        }
        if (bad || !nld || inc < 0)
            continue;
        mi = &o->i[inc];
        if (mi->guard >= 0 || mi->nop != 2 || mi->op[0].v != c || mi->op[1].v != c || mi->op[0].half || mi->op[1].half || mi->op[1].def ||
            (strncmp(mi->text, "IADD \1" "0, \1" "1, 0x", 15) && strncmp(mi->text, "IADD.64 \1" "0, \1" "1, 0x", 18)))
            continue;
        step = strtol(strstr(mi->text, ", 0x") + 4, &ep, 16);
        if (*ep || step < 1 || step > 0x10000000L)
            continue;
        if (!strncmp(mi->text, "IADD \1", 6) && o->vkind[c] != PX_R_B32)
            continue;
        n = t - 1 - (h + 1); /* (the body without the test) */
        /* which values are the body's own (written before read: renamed in the first three bodies) */
        ren = (int *)malloc((size_t)(nv0 + 1) * sizeof(int));
        fr = (int *)calloc((size_t)nv0 + 1, sizeof(int)); /* 0 not named, 1 read first, 2 written first */
        for (j = h + 1; j < t - 1; j++) {
            mi = &o->i[j];
            if (mi->guard >= 0 && !fr[mi->guard])
                fr[mi->guard] = 1;
            for (k = 0; k < mi->nop; k++)
                if (!mi->op[k].def && !fr[mi->op[k].v])
                    fr[mi->op[k].v] = 1;
            for (k = 0; k < mi->nop; k++)
                if (mi->op[k].def && !fr[mi->op[k].v])
                    fr[mi->op[k].v] = mi->guard < 0 && ((mi->op[k].def == 1 && !mi->op[k].half) || mi->op[k].def == 2) ? 2 : 1;
        }
        /* what waits for a load, in one body; what is carried and written by that */
        post = (unsigned char *)calloc((size_t)n + 1, 1);
        taint = (unsigned char *)calloc((size_t)nv0 + 1, 1);
        carw = (unsigned char *)calloc((size_t)nv0 + 1, 1);
        carr = (unsigned char *)calloc((size_t)nv0 + 1, 1);
        do {
            ch = 0;
            memset(taint, 0, (size_t)nv0 + 1);
            memset(carw, 0, (size_t)nv0 + 1);
            memset(carr, 0, (size_t)nv0 + 1);
            for (j = 0; j < n; j++) {
                int rd = 0;
                mi = &o->i[h + 1 + j];
                if (h + 1 + j == inc)
                    continue;
                if (mi->guard >= 0 && taint[mi->guard])
                    rd = 1;
                for (k = 0; k < mi->nop; k++)
                    if (!mi->op[k].def && taint[mi->op[k].v])
                        rd = 1;
                if (rd && !post[j])
                    post[j] = 1, ch = 1;
                if (post[j] || u4_load(mi->text))
                    for (k = 0; k < mi->nop; k++)
                        if (mi->op[k].def)
                            taint[mi->op[k].v] = 1;
                if (post[j]) {
                    for (k = 0; k < mi->nop; k++)
                        if (fr[mi->op[k].v] == 1)
                            (mi->op[k].def ? carw : carr)[mi->op[k].v] = 1;
                    if (mi->guard >= 0 && fr[mi->guard] == 1)
                        carr[mi->guard] = 1;
                }
            }
            /* a part in front that comes after a waiting one in the body and writes what that one reads or
               writes, or reads or writes what is carried and written by the waiting ones, or writes what
               they read of the carried, waits too */
            for (j = 0; j < n; j++) {
                int y, hit = 0;
                if (post[j] || h + 1 + j == inc)
                    continue;
                mi = &o->i[h + 1 + j];
                for (k = 0; k < mi->nop && !hit; k++) {
                    int v = mi->op[k].v;
                    if (carw[v] || (mi->op[k].def && carr[v]))
                        hit = 1;
                    for (y = 0; y < j && !hit && mi->op[k].def; y++)
                        if (post[y]) {
                            const struct px_minsn *my = &o->i[h + 1 + y];
                            int z;
                            for (z = 0; z < my->nop; z++)
                                if (my->op[z].v == v)
                                    hit = 1;
                            if (my->guard == v)
                                hit = 1;
                        }
                }
                if (mi->guard >= 0 && carw[mi->guard])
                    hit = 1;
                if (hit)
                    post[j] = 1, ch = 1;
            }
        } while (ch);
        for (j = 0; j < n; j++)
            if (!post[j] && u4_load(o->i[h + 1 + j].text))
                npre++;
        if (!npre || 4 * step > 0x7fffffffL) {
            free(ren), free(fr), free(post), free(taint), free(carw), free(carr);
            continue;
        }
        /* registers: three bodies' own, t and q */
        newx = 0;
        for (i = 0; i < nv0; i++)
            if (fr[i] == 2)
                newx++;
        o->vkind = (unsigned char *)realloc(o->vkind, (size_t)(nv0 + 3 * newx + 3));
        map = (int *)malloc((size_t)(3 * (nv0 + 1)) * sizeof(int));
        for (kk = 0; kk < 3; kk++)
            for (i = 0; i < nv0; i++) {
                map[kk * (nv0 + 1) + i] = i;
                if (fr[i] == 2) {
                    o->vkind[o->nv] = o->vkind[i];
                    map[kk * (nv0 + 1) + i] = o->nv++;
                }
            }
        o->vkind = (unsigned char *)realloc(o->vkind, (size_t)(o->nv + 8));
        cv[0] = c;
        for (kk = 1; kk <= 4; kk++) {
            cv[kk] = o->nv;
            o->vkind[o->nv++] = o->vkind[c];
        }
        /* (PX_UNROLL4RR: the parts in front of the four go one instruction of each in turn when none of them
           writes what is carried - four chains of address arithmetic side by side. Not by default: nwc's sum of
           squares over 16M values had 54 registers for 36 and was no faster) */
        rr = getenv("PX_UNROLL4RR") != 0;
        for (j = h + 1; j < t - 1 && rr; j++)
            if (j != inc && !post[j - h - 1])
                for (k = 0; k < o->i[j].nop; k++)
                    if (o->i[j].op[k].def && fr[o->i[j].op[k].v] == 1)
                        rr = 0;
        tv = o->nv;
        o->vkind[o->nv++] = o->vkind[c];
        qv = o->nv;
        o->vkind[o->nv++] = PX_R_PRED;
        L1 = o->nlab++, L2 = o->nlab++;
        LX = t + 1 < ni && o->i[t + 1].label >= 0 && !o->i[t + 1].text[0] ? o->i[t + 1].label : -1;
        nw = (struct px_minsn *)malloc((size_t)(ni + 5 * n + 32) * sizeof *nw);
        n2 = 0;
        for (j = 0; j < h; j++) {
            nw[n2] = o->i[j];
            if (nw[n2].target == L)
                nw[n2].target = L1;
            n2++;
        }
#define U4_LABEL(l_) do { mi = &nw[n2++]; memset(mi, 0, sizeof *mi); mi->guard = mi->target = -1; mi->label = (l_); mi->stmt = o->i[h].stmt; } while (0)
#define U4_BRA(g_, neg_, l_) do { mi = &nw[n2++]; memset(mi, 0, sizeof *mi); strcpy(mi->text, "BRA"); mi->guard = (g_); mi->gneg = (neg_); \
        mi->label = -1; mi->target = (l_); mi->stmt = o->i[h].stmt; } while (0)
#define U4_TEST(g_, neg_, l_) do { \
        mi = &nw[n2++]; *mi = o->i[inc]; mi->op[0].v = tv; mi->op[0].def = 1; mi->op[1].v = c; \
        sprintf(strstr(mi->text, ", 0x") + 2, "0x%lx", 3 * step); \
        mi = &nw[n2++]; *mi = *cm; mi->op[0].v = qv; mi->op[1].v = tv; \
        U4_BRA(g_, neg_, l_); } while (0)
        U4_LABEL(L1);
        if (e >= 0)
            for (j = h + 1; j < t - 1; j++)
                if (o->i[j].nop == 1 && o->i[j].op[0].def && o->i[j].op[0].v == e)
                    nw[n2++] = o->i[j];
        U4_TEST(qv, 1, L);
        U4_LABEL(L2);
        /* (the count of each body: c + k step before the body's own addition, c + (k + 1) step after it) */
        for (kk = 1; kk <= 4; kk++) {
            mi = &nw[n2++];
            *mi = o->i[inc];
            mi->op[0].v = cv[kk];
            sprintf(strstr(mi->text, ", 0x") + 2, "0x%lx", kk * step);
        }
        for (kk = 0; kk < 8; kk++) {
            int want = kk >= 4, j0, j1, cp0, cp1, cp;
            if (want || !rr)
                j0 = 0, j1 = n, cp0 = cp1 = kk & 3;
            else if (kk)
                continue;
            else
                j0 = 0, j1 = n, cp0 = 0, cp1 = 3;
            for (j = j0; j < j1; j++)
                for (cp = cp0; cp <= cp1; cp++) {
                    if (post[j] != want || h + 1 + j == inc)
                        continue;
                    mi = &nw[n2++];
                    *mi = o->i[h + 1 + j];
                    if (cp < 3) {
                        for (k = 0; k < mi->nop; k++)
                            mi->op[k].v = map[cp * (nv0 + 1) + mi->op[k].v];
                        if (mi->guard >= 0)
                            mi->guard = map[cp * (nv0 + 1) + mi->guard];
                    }
                    for (k = 0; k < mi->nop; k++)
                        if (mi->op[k].v == c && !mi->op[k].def)
                            mi->op[k].v = cv[h + 1 + j < inc ? cp : cp + 1];
                }
        }
        mi = &nw[n2++];
        *mi = o->i[inc];
        sprintf(strstr(mi->text, ", 0x") + 2, "0x%lx", 4 * step);
        U4_TEST(qv, 0, L2);
        if (LX < 0)
            LX = o->nlab++;
        nw[n2++] = *cm;
        U4_BRA(br->guard, 1, LX);
        for (j = h; j <= t; j++)
            nw[n2++] = o->i[j];
        if (t + 1 >= ni || o->i[t + 1].label != LX)
            U4_LABEL(LX);
        for (j = t + 1; j < ni; j++) {
            nw[n2] = o->i[j];
            if (nw[n2].target == L)
                nw[n2].target = L1;
            n2++;
        }
#undef U4_LABEL
#undef U4_BRA
#undef U4_TEST
        if (getenv("PX_UNROLL4LOG")) {
            fprintf(stderr, "unroll4: the loop at %d (statement %d): %d instructions, %d of them and %d loads in front\n", h, o->i[h].stmt, n, n - (int)0, npre);
            if (atoi(getenv("PX_UNROLL4LOG")) > 1) {
                char bf[PX_MTEXT + 80];
                for (j = h; j < n2 && j < h + 6 * n + 24; j++) {
                    px_mprint(o, &nw[j], bf);
                    fprintf(stderr, "  %s%s%d\n", bf, nw[j].label >= 0 ? "   :L" : "", nw[j].label);
                }
            }
        }
        free(o->i);
        o->i = nw;
        o->ni = n2;
        free(ren), free(fr), free(post), free(taint), free(carw), free(carr), free(map);
        done++;
        h += 5 * n + 8; /* (past what was made) */
    }
    free(pk);
}

/* 64-bit values whose upper half nothing reads are 32-bit ones (ptxas does the same): mcc computes an index of
   int64_t through 64-bit additions, shifts and masks and keeps the lower half of the result (cvt.u32.u64), and
   each step was two instructions or an IADD.64 and its copies. Which halves an instruction reads and writes is
   taken from the machine's description (the instruction assembled with registers of its own for each operand,
   sass_roles). Until nothing changes: an instruction that writes only upper halves nobody reads goes; IADD.64,
   MOV.64, SEL.64 and IMAD.WIDE(.U32) whose result's upper half nobody reads become IADD, MOV, SEL and IMAD; a
   64-bit register then named only by its lower half is a 32-bit one. PX_NONARROW; PX_NARROWLOG. */
static void cl_narrow(struct px_mfunc *o)
{
    int ni = o->ni, nv = o->nv, i, k, u, round, ndel = 0, nrw = 0, nk = 0;
    int *fake = (int *)malloc((size_t)(nv + 1) * sizeof(int)), *keep = o->phys;
    unsigned char *hird = (unsigned char *)malloc((size_t)nv + 1), *wide = (unsigned char *)malloc((size_t)nv + 1);
    char line[PX_MTEXT + 80];
    const char *er;
    struct sass_insn si;
    struct sass_ru ru;
    if (getenv("PX_NONARROW") || px_isel_safe || ni < 2) {
        free(fake), free(hird), free(wide);
        return;
    }
    for (i = 0; i < nv; i++)
        fake[i] = -1;
    for (round = 0; round < 8; round++) {
        int ch = 0;
        memset(hird, 0, (size_t)nv + 1);
        memset(wide, 0, (size_t)nv + 1); /* (named as 64 bits somewhere, or in an instruction not understood) */
        for (i = 0; i < ni; i++) {
            struct px_minsn *mi = &o->i[i];
            int np = 0, nr = 0, ok;
            if (!mi->text[0])
                continue;
            for (k = 0; k < mi->nop; k++)
                fake[mi->op[k].v] = -1;
            if (mi->guard >= 0)
                fake[mi->guard] = -1;
            for (k = 0; k < mi->nop; k++) {
                int v = mi->op[k].v;
                if (fake[v] >= 0)
                    continue;
                fake[v] = o->vkind[v] == PX_R_PRED ? np++ : 8 + 8 * nr++;
            }
            if (mi->guard >= 0 && fake[mi->guard] < 0)
                fake[mi->guard] = np++;
            /* (the description's widths are trusted for arithmetic only: any other instruction reads and writes
               its 64-bit registers whole) */
            plain_wide = 1;
            ok = mi->nop <= 9 && np <= 6 && mi->target < 0 && !strchr(mi->text, '%') && plain(mi);
            plain_wide = 0;
            if (ok) {
                o->phys = fake;
                px_mprint_phys(o, mi, line);
                o->phys = keep;
                ok = px_asm(line, 0, &si, &er) != 0 && si.cls >= 0;
            }
            if (ok) {
                sass_roles(&si, &ru);
                if (ru.flags & SASS_RU_UNSURE)
                    ok = 0;
            }
            for (k = 0; k < mi->nop; k++) {
                int v = mi->op[k].v, inb = 0;
                const char *q_;
                if (o->vkind[v] != PX_R_B64)
                    continue;
                /* (an operand the text does not name - a call's arguments, a pack's further members - is read
                   and written whole, for all that is known here) */
                for (q_ = mi->text; *q_ && !(q_[0] == 1 && q_[1] == '0' + k); q_++)
                    inb += *q_ == '[' ? 1 : *q_ == ']' ? -1 : 0;
                /* (nor is an address: "ATOMG.E.CAS PT, R4, [R10], ..." reads R10 and R11, the description has one) */
                if (!ok || !*q_ || inb) {
                    hird[v] = wide[v] = 1;
                    continue;
                }
                for (u = 0; u < ru.nu; u++)
                    if (ru.use[u].kind == SASS_RK_R && fake[v] < ru.use[u].n + ru.use[u].w && ru.use[u].n <= fake[v] + 1) {
                        if (ru.use[u].n <= fake[v] + 1 && fake[v] + 1 < ru.use[u].n + ru.use[u].w)
                            hird[v] = 1;
                        if (ru.use[u].w > 1)
                            wide[v] = 1;
                    }
                for (u = 0; u < ru.nd; u++)
                    if (ru.def[u].kind == SASS_RK_R && fake[v] < ru.def[u].n + ru.def[u].w && ru.def[u].n <= fake[v] + 1 &&
                        (ru.def[u].w > 1 || ru.def[u].n == fake[v] + 1))
                        wide[v] = 1;
            }
        }
        for (i = 0; i < ni; i++) {
            struct px_minsn *mi = &o->i[i];
            const char *t = mi->text;
            int d, only = 1;
            if (!t[0] || mi->nop < 1 || !mi->op[0].def || o->vkind[mi->op[0].v] != PX_R_B64 || hird[mi->op[0].v])
                continue;
            for (k = 1; k < mi->nop; k++)
                if (mi->op[k].def)
                    only = 0;
            d = mi->op[0].v;
            if (!only)
                continue;
            /* (the upper half alone, which nobody reads) */
            if (mi->op[0].half == 1 && plain(mi)) {
                mi->text[0] = 0;
                mi->nop = 0;
                mi->guard = -1;
                ndel++, ch = 1;
                continue;
            }
            if (mi->op[0].half)
                continue;
            {
                /* (IMAD.WIDE as the machine's text has it: a product by a power of two with no addend is
                   IMAD.SHL.U32; and the new form must be one the assembler has, else the old one stays) */
                char nt[PX_MTEXT], old[PX_MTEXT];
                const char *im = strstr(t, ", 0x");
                unsigned long m = im ? strtoul(im + 4, 0, 16) : 0;
                int q;
                if (!strncmp(t, "IADD.64 ", 8) || !strncmp(t, "MOV.64 ", 7) || !strncmp(t, "SEL.64 ", 7)) {
                    const char *x = strchr(t, '.');
                    sprintf(nt, "%.*s%s", (int)(x - t), t, x + 3);
                } else if (!strncmp(t, "IMAD.WIDE ", 10) || !strncmp(t, "IMAD.WIDE.U32 ", 14))
                    sprintf(nt, "%s %s", m && !(m & (m - 1)) && !strcmp(t + strlen(t) - 4, ", RZ") ? "IMAD.SHL.U32" : "IMAD", strchr(t, ' ') + 1);
                else
                    continue;
                strcpy(old, t);
                strcpy(mi->text, nt);
                for (k = 0; k < mi->nop; k++)
                    fake[mi->op[k].v] = -1;
                if (mi->guard >= 0)
                    fake[mi->guard] = -1;
                for (k = 0, q = 0; k < mi->nop; k++)
                    if (fake[mi->op[k].v] < 0)
                        fake[mi->op[k].v] = o->vkind[mi->op[k].v] == PX_R_PRED ? 0 : 8 + 8 * q++;
                if (mi->guard >= 0 && fake[mi->guard] < 0)
                    fake[mi->guard] = 1;
                o->phys = fake;
                px_mprint_phys(o, mi, line);
                o->phys = keep;
                if (!px_asm(line, 0, &si, &er) || si.cls < 0)
                    strcpy(mi->text, old);
                else
                    nrw++, ch = 1;
            }
            (void)d;
        }
        if (!ch) {
            /* (named only by its lower half: a register of 32 bits) */
            for (i = 0; i < nv; i++)
                if (o->vkind[i] == PX_R_B64 && !wide[i] && !hird[i]) {
                    int named = 0;
                    for (k = 0; k < o->npack && !named; k++)
                        if (o->pack[k].g == i)
                            named = 1;
                    if (!named)
                        o->vkind[i] = PX_R_B32, nk++;
                }
            break;
        }
    }
    if (ndel) {
        int j = 0;
        for (i = 0; i < ni; i++)
            if (o->i[i].text[0] || o->i[i].label >= 0)
                { if (j != i) o->i[j] = o->i[i]; j++; }
        o->ni = j;
    }
    if (getenv("PX_NARROWLOG"))
        fprintf(stderr, "narrow: %d upper halves nobody reads go, %d instructions of 64 bits are of 32, %d registers of 64 bits are of 32\n", ndel, nrw, nk);
    free(fake), free(hird), free(wide);
}

/* What a loop computes anew each time round though nothing it reads changes there goes in front of the loop
   (only with PX_LICM set: the stem kernel gains nothing by it). The loops are the natural ones: a block that every way to the source of a branch back
   to it passes, with what reaches that source without passing it; of 600 instructions at most (what is
   taken out stays alive through the loop: not out of the long ones; PX_LICMMAX). Taken out is an instruction
   that only computes, without a guard, into a register of 32 bits (no predicate: the machine has seven, and
   the fp4 wgrad kernel was refused for more alive at once) that nothing else writes, from registers
   that nothing in the loop writes; then the ones that read only such. They go before the loop's first block
   if the block before it runs into it from outside, else to the function's end with a branch to the loop;
   a branch to the loop from outside goes to them. */
static void cl_licm(struct px_mfunc *o)
{
    int nv = o->nv, i, j, k, round;
    int *ndef = (int *)calloc((size_t)nv + 1, sizeof(int)), *inl = (int *)calloc((size_t)nv + 1, sizeof(int));
    unsigned char *pk = (unsigned char *)calloc((size_t)nv + 1, 1);
    int lim = getenv("PX_LICMMAX") ? atoi(getenv("PX_LICMMAX")) : 600;
    if (!getenv("PX_LICM") || o->ni < 4) {
        free(ndef);
        free(inl);
        free(pk);
        return;
    }
    for (i = 0; i < o->npack; i++) {
        pk[o->pack[i].g] = 1;
        for (k = 0; k < o->pack[i].n; k++)
            pk[o->pack[i].v[k]] = 1;
    }
    for (i = 0; i < o->ni; i++)
        for (k = 0; k < o->i[i].nop; k++)
            if (o->i[i].op[k].def)
                ndef[o->i[i].op[k].v]++;
    for (round = 0; round < 4000; round++) {
        int ni = o->ni, nb = 0, b, e, sp, again, did = 0;
        int *blk = (int *)malloc((size_t)(ni + 1) * sizeof(int)), *first, *last, *lab2blk, *pc, *pl, *fill, *stk, *mark, *hd;
        unsigned char *reach, *inloop, *taken = (unsigned char *)calloc((size_t)ni + 1, 1);
        unsigned long *dm, *td;
        size_t W;
        struct px_minsn *tmp = (struct px_minsn *)malloc((size_t)ni * sizeof *tmp);
        for (i = 0; i < ni; i++) {
            if (i && (o->i[i].label >= 0 || o->i[i - 1].target >= 0 || !strcmp(o->i[i - 1].text, "EXIT")))
                nb++;
            blk[i] = nb;
        }
        nb++;
        W = ((size_t)nb + 63) / 64;
        first = (int *)malloc((size_t)(8 * nb + 16) * sizeof(int));
        last = first + nb + 1;
        pc = last + nb + 1;
        pl = pc + nb + 2;      /* (2 nb) */
        fill = pl + 2 * nb + 2;
        stk = fill + nb + 1;
        mark = stk + nb + 1;
        hd = (int *)malloc((size_t)(nb + 1) * sizeof(int));
        lab2blk = (int *)malloc((size_t)(o->nlab + 1) * sizeof(int));
        reach = (unsigned char *)calloc((size_t)(2 * nb + 2), 1);
        inloop = reach + nb + 1;
        dm = (unsigned long *)malloc(((size_t)nb + 1) * W * sizeof *dm);
        td = (unsigned long *)malloc((W + 1) * sizeof *td);
        for (i = 0; i < o->nlab; i++)
            lab2blk[i] = -1;
        for (i = 0; i < ni; i++) {
            if (!i || blk[i] != blk[i - 1])
                first[blk[i]] = i;
            last[blk[i]] = i;
            if (o->i[i].label >= 0 && o->i[i].label < o->nlab)
                lab2blk[o->i[i].label] = blk[i];
        }
#define LI_SUCC(b_, s0, s1) do { const struct px_minsn *m_ = &o->i[last[b_]]; int u_ = (m_->target >= 0 || !strcmp(m_->text, "EXIT")) && m_->guard < 0 && !m_->fall; \
        s0 = !u_ && (b_) + 1 < nb ? (b_) + 1 : -1; s1 = m_->target >= 0 && m_->target < o->nlab ? lab2blk[m_->target] : -1; } while (0)
        for (b = 0; b <= nb; b++)
            pc[b] = 0;
        for (b = 0; b < nb; b++) {
            int s0, s1;
            LI_SUCC(b, s0, s1);
            if (s0 >= 0)
                pc[s0 + 1]++;
            if (s1 >= 0)
                pc[s1 + 1]++;
        }
        for (b = 0; b < nb; b++)
            pc[b + 1] += pc[b];
        for (b = 0; b < nb; b++)
            fill[b] = pc[b];
        for (b = 0; b < nb; b++) {
            int s0, s1;
            LI_SUCC(b, s0, s1);
            if (s0 >= 0)
                pl[fill[s0]++] = b;
            if (s1 >= 0)
                pl[fill[s1]++] = b;
        }
        sp = 0;
        stk[sp++] = 0;
        reach[0] = 1;
        while (sp) {
            int s0, s1;
            b = stk[--sp];
            LI_SUCC(b, s0, s1);
            if (s0 >= 0 && !reach[s0]) {
                reach[s0] = 1;
                stk[sp++] = s0;
            }
            if (s1 >= 0 && !reach[s1]) {
                reach[s1] = 1;
                stk[sp++] = s1;
            }
        }
        memset(dm, 0xff, (size_t)nb * W * sizeof *dm);
        memset(dm, 0, W * sizeof *dm);
        dm[0] = 1;
        do {
            again = 0;
            for (b = 1; b < nb; b++) {
                size_t x;
                if (!reach[b])
                    continue;
                memset(td, 0xff, W * sizeof *td);
                for (e = pc[b]; e < pc[b + 1]; e++)
                    if (reach[pl[e]])
                        for (x = 0; x < W; x++)
                            td[x] &= dm[(size_t)pl[e] * W + x];
                td[(size_t)b / 64] |= 1ul << (b % 64);
                if (memcmp(td, dm + (size_t)b * W, W * sizeof *td)) {
                    memcpy(dm + (size_t)b * W, td, W * sizeof *td);
                    again = 1;
                }
            }
        } while (again);
        for (b = 0; b < nb; b++)
            mark[b] = -1;
        for (b = 1; b < nb && !did; b++) {
            int size = 0, nh = 0, ch, lab, nbody = 0, x, outfall;
            if (!reach[b])
                continue;
            /* (b as the head of a loop: its body, in stk[nb..]... kept in hd) */
            sp = 0;
            for (e = pc[b]; e < pc[b + 1]; e++) {
                int u = pl[e];
                if (reach[u] && (dm[(size_t)u * W + (size_t)b / 64] >> (b % 64) & 1) && mark[u] != b) {
                    mark[u] = b;
                    stk[sp++] = u;
                }
            }
            if (!sp)
                continue;
            mark[b] = b;
            hd[nbody++] = b;
            while (sp) {
                int u = stk[--sp];
                if (u == b)
                    continue;
                hd[nbody++] = u;
                for (e = pc[u]; e < pc[u + 1]; e++)
                    if (reach[pl[e]] && mark[pl[e]] != b) {
                        mark[pl[e]] = b;
                        stk[sp++] = pl[e];
                    }
            }
            /* (hd may hold b twice: it is its own source) */
            for (x = 0; x < nbody; x++)
                inloop[hd[x]] = 1;
            for (x = 0; x < nb; x++)
                if (inloop[x])
                    size += last[x] - first[x] + 1;
            lab = o->i[first[b]].label;
            if (size <= lim && lab >= 0) {
                for (x = 0; x < nb; x++)
                    if (inloop[x])
                        for (j = first[x]; j <= last[x]; j++)
                            for (k = 0; k < o->i[j].nop; k++)
                                if (o->i[j].op[k].def)
                                    inl[o->i[j].op[k].v] = b + 1;
                do {
                    ch = 0;
                    for (x = 0; x < nb; x++)
                        if (inloop[x])
                            for (j = first[x]; j <= last[x]; j++) {
                                struct px_minsn *mi = &o->i[j];
                                int v;
                                if (taken[j] || !mi->text[0] || !plain(mi) || mi->guard >= 0 || mi->label >= 0 || mi->target >= 0 || mi->nop < 1 || !mi->op[0].def)
                                    continue;
                                v = mi->op[0].v;
                                if (ndef[v] != 1 || (pk[v] && !getenv("PX_LICMPK")) || mi->op[0].half || (o->vkind[v] != PX_R_B32 && o->vkind[v] != PX_R_F32))
                                    continue;
                                for (k = 1; k < mi->nop; k++)
                                    if (mi->op[k].def || inl[mi->op[k].v] == b + 1)
                                        break;
                                if (k < mi->nop)
                                    continue;
                                tmp[nh++] = *mi;
                                inl[v] = 0;
                                taken[j] = 1;
                                ch = 1;
                            }
                } while (ch);
                for (x = 0; x < nb; x++)
                    if (inloop[x])
                        for (j = first[x]; j <= last[x]; j++)
                            for (k = 0; k < o->i[j].nop; k++)
                                if (o->i[j].op[k].def)
                                    inl[o->i[j].op[k].v] = 0;
            }
            /* (does the block before run into the loop's first block from outside?) */
            outfall = 0;
            if (!inloop[b - 1] && reach[b - 1]) {
                int s0, s1;
                LI_SUCC(b - 1, s0, s1);
                (void)s1;
                outfall = s0 == b;
            }
            if (nh >= (outfall ? 1 : 3)) {
                struct px_minsn *nw = (struct px_minsn *)malloc((size_t)(ni + 3) * sizeof *nw);
                int n2 = 0, nl = o->nlab++, h = first[b];
                if (getenv("PX_LICMLOG"))

                if (getenv("PX_LICMLOG") && atoi(getenv("PX_LICMLOG")) > 1) {
                    char bf[PX_MTEXT + 80];
                    for (j = 0; j < nh; j++) {
                        px_mprint(o, &tmp[j], bf);
                        fprintf(stderr, "   %s\n", bf);
                    }
                    if (atoi(getenv("PX_LICMLOG")) > 2)
                        for (j = h - 6; j < ni && j < h + size + 12; j++) {
                            px_mprint(o, &o->i[j], bf);
                            fprintf(stderr, " %c%c %d: L%d %s -> L%d g%d\n", inloop[blk[j]] ? '|' : ' ', taken[j] ? 'T' : ' ', j, o->i[j].label, bf, o->i[j].target, o->i[j].guard);
                        }
                    for (x = 0; x < nb; x++)
                        if (inloop[x])
                            fprintf(stderr, "  block %d: %d..%d label %d, ends: %.12s -> L%d\n", x, first[x], last[x], o->i[first[x]].label, o->i[last[x]].text, o->i[last[x]].target);
                }
                for (j = 0; j < ni; j++)
                    if (!inloop[blk[j]] && o->i[j].target == lab)
                        o->i[j].target = nl;
                for (j = 0; j < (outfall ? h : ni); j++)
                    if (!taken[j])
                        nw[n2++] = o->i[j];
                { /* (the label on a line of its own: what px_ra puts before an instruction must be under it) */
                    struct px_minsn *lm = &nw[n2++];
                    memset(lm, 0, sizeof *lm);
                    lm->guard = lm->target = -1;
                    lm->label = nl;
                    lm->stmt = o->i[h].stmt >= 0 ? o->i[h].stmt : 0;
                }
                for (j = 0; j < nh; j++)
                    nw[n2++] = tmp[j];
                if (outfall) {
                    for (j = h; j < ni; j++)
                        if (!taken[j])
                            nw[n2++] = o->i[j];
                } else {
                    struct px_minsn *bm = &nw[n2++];
                    memset(bm, 0, sizeof *bm);
                    strcpy(bm->text, "BRA");
                    bm->guard = bm->label = -1;
                    bm->target = lab;
                    bm->stmt = o->i[h].stmt >= 0 ? o->i[h].stmt : 0;
                }
                free(o->i);
                o->i = nw;
                o->ni = n2;
                did = 1;
            } else if (nh) /* (too few for a branch of their own: they stay) */
                memset(taken, 0, (size_t)ni);
            for (x = 0; x < nbody; x++)
                inloop[hd[x]] = 0;
        }
#undef LI_SUCC
        free(blk);
        free(first);
        free(hd);
        free(lab2blk);
        free(reach);
        free(dm);
        free(td);
        free(tmp);
        free(taken);
        if (!did)
            break;
    }
    free(ndef);
    free(inl);
    free(pk);
}

#define CL_ARM 32
#define CL_ARMU 320
#define CL_INSMAX 256 /* (comparisons the other way round that if-conversion adds to a function) */
/* An instruction that only computes, of any width: plain()'s kinds with the wide forms (IADD.64, SEL.64,
   ISETP.*.S64, IMAD.WIDE, SHF.*.U64, MOV.64). */
static int cl_pure(const struct px_minsn *mi)
{
    static const char *const ok[] = {"MOV", "SEL", "LOP3", "IADD", "SHF", "IMAD", "PRMT", "LEA", "ISETP", "FSETP", "FADD", "FMUL", "FFMA",
                                     "FSEL", "FMNMX", "VIMNMX", "IABS", "POPC", "BREV", "FLO", "PLOP3", "I2FP", "HADD2", "HMUL2", "HFMA2", "F2FP",
                                     "F2F", "F2I", "I2F", "FRND", "MUFU", "DADD", "DMUL", "DFMA", "DSETP", 0};
    char m[40];
    int k, n = 0;
    const char *p = mi->text;
    if (!*p || mi->target >= 0 || mi->nop > 9 || strchr(mi->text, '%') || strchr(mi->text, '['))
        return 0;
    for (p = mi->text; (p = strstr(p, "UR")) != 0; p += 2)
        if (p[2] >= '0' && p[2] <= '9')
            return 0;
    for (p = mi->text; *p && *p != ' ' && *p != '.' && n < 39; p++)
        m[n++] = *p;
    m[n] = 0;
    for (k = 0; ok[k]; k++)
        if (!strcmp(m, ok[k]))
            return 1;
    return 0;
}

/* A branch over a stretch that writes the branch's own predicate - "setp p0; @!p0 bra L; ...; setp p0, ..." as
   PTX has it everywhere, one predicate for all - cannot give the stretch its condition as a guard. The
   branch gets a predicate of its own, a copy (p AND p), where the stretch is otherwise one that
   cleanup's last step can put under a guard: short, without labels but the second arm's. (PX_NOPSPLIT;
   not when selecting again after the predicates did not suffice.) */
static int cl_conv(const struct px_minsn *mi, int g);
static void cl_predsplit(struct px_mfunc *o)
{
    int ni = o->ni, i, j, k, nnew = 0, ndup = 0, *at, armmax = getenv("PX_IFCARM") ? atoi(getenv("PX_IFCARM")) : 32;
    int *refs;
    struct px_minsn *nw;
    if (px_isel_safe || getenv("PX_NOPSPLIT") || getenv("PX_NOIFC") || ni < 3)
        return;
    at = (int *)calloc((size_t)ni + 1, sizeof(int));
    refs = (int *)calloc((size_t)o->nlab + 1, sizeof(int));
    for (i = 0; i < ni; i++)
        if (o->i[i].target >= 0 && o->i[i].target < o->nlab)
            refs[o->i[i].target]++;
    for (i = 0; i < ni; i++) {
        const struct px_minsn *br = &o->i[i];
        int g = br->guard, wr = 0, n = 0, e = -1, ok = 1, join = 0;
        if (strcmp(br->text, "BRA") || g < 0 || br->target < 0 || br->target >= o->nlab || br->fall)
            continue;
        for (j = i + 1; j < ni && ok; j++) {
            const struct px_minsn *mi = &o->i[j];
            if (mi->label == br->target) {
                join = 1;
                break;
            }
            if (mi->label >= 0)
                ok = 0;
            else if (!mi->text[0])
                continue;
            else if (!strcmp(mi->text, "BRA") && mi->guard < 0 && mi->target >= 0 && mi->target < o->nlab && !mi->fall) {
                e = j;
                break;
            } else if (!cl_conv(mi, -1) || ++n > armmax)
                ok = 0;
            else
                for (k = 0; k < mi->nop; k++)
                    if (mi->op[k].v == g && mi->op[k].def)
                        wr = 1;
        }
        if (!ok || (!join && e < 0))
            continue;
        if (e >= 0) {
            n = 0;
            for (j = e + 1; j < ni && !o->i[j].text[0] && o->i[j].label < 0; j++)
                ;
            if (j >= ni || o->i[j].label != br->target || refs[br->target] != 1 || o->i[e].target == br->target)
                continue;
            join = 0;
            for (k = j; j < ni && ok; j++) {
                const struct px_minsn *mi = &o->i[j];
                int q;
                if (j != k && mi->label == o->i[e].target) {
                    join = 1;
                    break;
                }
                if (j != k && mi->label >= 0)
                    ok = 0;
                else if (!mi->text[0])
                    continue;
                else if (!cl_conv(mi, -1) || ++n > armmax)
                    ok = 0;
                else
                    for (q = 0; q < mi->nop; q++)
                        if (mi->op[q].v == g && mi->op[q].def)
                            wr = 1;
            }
            if (!ok || !join)
                continue;
        }
        if (wr) {
            at[i] = 1;
            nnew++;
        }
    }
    if (nnew) {
        o->vkind = (unsigned char *)realloc(o->vkind, (size_t)(o->nv + nnew + 1));
        nw = (struct px_minsn *)malloc(((size_t)ni + (size_t)nnew + 1) * sizeof *nw);
        for (i = 0, j = 0; i < ni; i++) {
            if (at[i]) {
                struct px_minsn *m = &nw[j++], *br;
                int c = o->nv++, g = o->i[i].guard, q, dj = -1, okd = 1;
                o->vkind[c] = PX_R_PRED;
                /* (the comparison that made the predicate, if it stands just before: made once more into
                   the copy - both at once, where a copy by PLOP3 waits 15 cycles for the first) */
                for (q = i - 1; q >= 0 && q >= i - 4 && dj < 0 && okd; q--) {
                    const struct px_minsn *d = &o->i[q];
                    if (d->target >= 0 || !strcmp(d->text, "EXIT"))
                        okd = 0;
                    else if (d->text[0] && d->nop > 0 && d->op[0].v == g && d->op[0].def) {
                        if (d->guard < 0 && d->op[0].def == 1 && cl_pure(d) && (!strncmp(d->text, "ISETP.", 6) || !strncmp(d->text, "FSETP.", 6)))
                            dj = q;
                        else
                            okd = 0;
                    } else if (d->label >= 0)
                        okd = 0;
                }
                if (dj >= 0 && okd && !getenv("PX_PSPLITCOPY")) {
                    const struct px_minsn *d = &o->i[dj];
                    int z, y;
                    for (z = 1; z < d->nop && okd; z++) {
                        if (d->op[z].v == g || d->op[z].def)
                            okd = 0;
                        for (q = dj + 1; q < i && okd; q++)
                            for (y = 0; y < o->i[q].nop; y++)
                                if (o->i[q].op[y].def && o->i[q].op[y].v == d->op[z].v)
                                    okd = 0;
                    }
                    for (q = dj + 1; q < i && okd; q++)
                        for (y = 0; y < o->i[q].nop; y++)
                            if (o->i[q].op[y].def && o->i[q].op[y].v == g)
                                okd = 0;
                } else
                    okd = 0;
                if (okd) {
                    *m = o->i[dj];
                    m->op[0].v = c;
                    ndup++;
                } else {
                    memset(m, 0, sizeof *m);
                    strcpy(m->text, "PLOP3.LUT \1" "0, PT, \1" "1, \1" "2, PT, 0x80, 0x8");
                    m->nop = 3;
                    m->op[0].v = c;
                    m->op[0].def = 1;
                    m->op[1].v = m->op[2].v = g;
                }
                m->guard = m->target = -1;
                /* (the branch's label, if it has one, stands on the copy) */
                m->label = o->i[i].label;
                m->stmt = o->i[i].stmt;
                br = &nw[j++];
                *br = o->i[i];
                br->label = -1;
                br->guard = c;
                continue;
            }
            nw[j++] = o->i[i];
        }
        free(o->i);
        o->i = nw;
        o->ni = j;
    }
    if (getenv("PX_IFCLOG"))
        fprintf(stderr, "ifc: %d branches with a predicate of their own, %d by the comparison made again\n", nnew, ndup);
    free(at);
    free(refs);
}

/* Which registers are alive where each block begins (a bit for each register, w words a block; blk: each
   instruction's block). Right for registers of 32 bits and predicates written whole: a write under a
   guard or of a part reads the register too. */
static unsigned *cl_livein(const struct px_mfunc *o, int **blkp, int *wp)
{
    int ni = o->ni, nv = o->nv, w = (nv + 31) / 32 + 1, nb = 0, i, k, b, ch;
    int *blk = (int *)malloc(((size_t)ni + 1) * sizeof(int)), *first, *last, *lab2blk;
    unsigned *in, *out, *gen, *kill;
    for (i = 0; i < ni; i++) {
        if (i && (o->i[i].label >= 0 || o->i[i - 1].target >= 0 || !strcmp(o->i[i - 1].text, "EXIT")))
            nb++;
        blk[i] = nb;
    }
    nb = ni ? nb + 1 : 0;
    first = (int *)malloc(((size_t)2 * nb + 2) * sizeof(int));
    last = first + nb + 1;
    lab2blk = (int *)malloc(((size_t)o->nlab + 1) * sizeof(int));
    for (i = 0; i < o->nlab; i++)
        lab2blk[i] = -1;
    for (i = 0; i < ni; i++) {
        if (!i || blk[i] != blk[i - 1])
            first[blk[i]] = i;
        last[blk[i]] = i;
        if (o->i[i].label >= 0 && o->i[i].label < o->nlab)
            lab2blk[o->i[i].label] = blk[i];
    }
    in = (unsigned *)calloc(((size_t)4 * nb + 1) * (size_t)w, sizeof(unsigned));
    out = in + (size_t)nb * w, gen = out + (size_t)nb * w, kill = gen + (size_t)nb * w;
#define LV_BIT(set, bb, v) ((set)[(size_t)(bb) * w + ((v) >> 5)] >> ((v) & 31) & 1)
#define LV_SET(set, bb, v) ((set)[(size_t)(bb) * w + ((v) >> 5)] |= 1u << ((v) & 31))
    for (i = 0; i < ni; i++) {
        const struct px_minsn *mi = &o->i[i];
        b = blk[i];
        if (mi->guard >= 0 && !LV_BIT(kill, b, mi->guard))
            LV_SET(gen, b, mi->guard);
        for (k = 0; k < mi->nop; k++) {
            int v = mi->op[k].v, whole = mi->op[k].def && (mi->op[k].def == 4 || (mi->guard < 0 && mi->op[k].def == 1 && !mi->op[k].half && cl_width(o->vkind[v]) == 1));
            if (!whole && !LV_BIT(kill, b, v))
                LV_SET(gen, b, v);
        }
        for (k = 0; k < mi->nop; k++) {
            int v = mi->op[k].v;
            if (mi->op[k].def && (mi->op[k].def == 4 || (mi->guard < 0 && mi->op[k].def == 1 && !mi->op[k].half && cl_width(o->vkind[v]) == 1)))
                LV_SET(kill, b, v);
        }
    }
    do {
        ch = 0;
        for (b = nb; b-- > 0;) {
            const struct px_minsn *mi = &o->i[last[b]];
            int uncond = (mi->target >= 0 || !strcmp(mi->text, "EXIT")) && mi->guard < 0 && !mi->fall, t = mi->target >= 0 && mi->target < o->nlab ? lab2blk[mi->target] : -1;
            if (!uncond && b + 1 < nb)
                for (k = 0; k < w; k++)
                    out[(size_t)b * w + k] |= in[(size_t)(b + 1) * w + k];
            if (t >= 0)
                for (k = 0; k < w; k++)
                    out[(size_t)b * w + k] |= in[(size_t)t * w + k];
            for (k = 0; k < w; k++) {
                unsigned x = gen[(size_t)b * w + k] | (out[(size_t)b * w + k] & ~kill[(size_t)b * w + k]);
                if (x != in[(size_t)b * w + k]) {
                    in[(size_t)b * w + k] = x;
                    ch = 1;
                }
            }
        }
    } while (ch);
#undef LV_BIT
#undef LV_SET
    free(first);
    free(lab2blk);
    *blkp = blk;
    *wp = w;
    return in;
}

/* Two branches to one place with only comparisons between them - "if (a && b)", as the front end writes it:
   "@!a BRA E; b = ...; @!b BRA E" - become one: the first comparison between them gets a as the predicate
   it is and-ed with (ISETP's last operand; that costs 5 cycles where a guard or PLOP3 costs 15), so b is
   false where a was, and the first branch goes. Where what the comparisons write is written again before
   it is read on every way from E, and b comes of that first comparison through and alone. Until nothing
   changes: "a && b && c" is two such. (PX_NOSHORTC; not when selecting again.) */
static void cl_shortc(struct px_mfunc *o)
{
    int round, total = 0, maxb = getenv("PX_SHORTCMAX") ? atoi(getenv("PX_SHORTCMAX")) : 8;
    if (px_isel_safe || getenv("PX_NOSHORTC") || getenv("PX_NOIFC") || o->ni < 4)
        return;
    for (round = 0; round < 8; round++) {
        int ni = o->ni, i, j, k, nnew = 0, *refs, *labpos, *lblk, lw;
        unsigned *lin = cl_livein(o, &lblk, &lw);
        refs = (int *)calloc((size_t)o->nlab + 1, sizeof(int));
        labpos = (int *)malloc(((size_t)o->nlab + 1) * sizeof(int));
        for (i = 0; i < o->nlab; i++)
            labpos[i] = -1;
        for (i = 0; i < ni; i++) {
            if (o->i[i].target >= 0 && o->i[i].target < o->nlab)
                refs[o->i[i].target]++;
            if (o->i[i].label >= 0 && o->i[i].label < o->nlab)
                labpos[o->i[i].label] = i;
        }
        for (i = 0; i < ni; i++) {
            struct px_minsn *br = &o->i[i], *fm = 0;
            int g = br->guard, n = 0, ok = 1, e = -1, S[16], nS = 0, W[40], nW = 0, x, gpr = 0;
            size_t tl;
            if (strcmp(br->text, "BRA") || g < 0 || !br->gneg || br->target < 0 || br->target >= o->nlab || br->fall || labpos[br->target] < 0)
                continue;
            for (j = i + 1; j < ni && ok; j++) {
                struct px_minsn *mi = &o->i[j];
                int isand, d;
                if (mi->label >= 0 && (mi->label >= o->nlab || refs[mi->label]))
                    ok = 0;
                else if (!mi->text[0])
                    continue;
                else if (!strcmp(mi->text, "BRA")) {
                    int y;
                    if (mi->guard >= 0 && mi->gneg && mi->target == br->target && !mi->fall)
                        e = j;
                    else if (mi->guard >= 0 && !mi->gneg && !mi->fall && mi->target != br->target && !getenv("PX_NOSHORTCI")) {
                        /* ("@!a BRA E; ...; @b BRA J; E: ...": the same, the second the other way round) */
                        for (y = j + 1; y < ni && !o->i[y].text[0] && o->i[y].label != br->target; y++)
                            ;
                        if (y < ni && o->i[y].label == br->target)
                            e = j;
                        else
                            ok = 0;
                    } else
                        ok = 0;
                    break;
                }
                isand = !strcmp(mi->text, "PLOP3.LUT \1" "0, PT, \1" "1, \1" "2, PT, 0x80, 0x8") && mi->nop == 3;
                /* (also what only computes into registers of its own, a few - "selp 1, 0; and 1; setp.ne" between
                   the two tests of nwc's fp8 staging; then the second branch gets "a AND b" by a PLOP3 of its
                   own, below. PX_NOSHORTCP) */
                if (mi->guard < 0 && mi->nop && mi->op[0].def == 1 && o->vkind[mi->op[0].v] != PX_R_PRED && cl_pure(mi) && strncmp(mi->text, "MUFU", 4) &&
                    !getenv("PX_NOSHORTCP") && nW < 39 && ++n <= 3 * maxb) {
                    for (k = 1; k < mi->nop; k++)
                        if (mi->op[k].def)
                            ok = 0;
                    W[nW++] = mi->op[0].v;
                    gpr = 1;
                    continue;
                }
                if (mi->guard >= 0 || ++n > 3 * maxb || nW >= 39 || !mi->nop || mi->op[0].def != 1 || o->vkind[mi->op[0].v] != PX_R_PRED ||
                    !(isand || ((!strncmp(mi->text, "ISETP.", 6) || !strncmp(mi->text, "FSETP.", 6)) && cl_pure(mi)))) {
                    ok = 0;
                    break;
                }
                for (k = 1; k < mi->nop; k++)
                    if (mi->op[k].def)
                        ok = 0;
                d = mi->op[0].v;
                W[nW++] = d;
                if (!fm) {
                    fm = mi;
                    S[nS++] = d;
                    continue;
                }
                /* (does it come of the first one through and?) */
                x = 0;
                if (isand) {
                    for (k = 0; k < nS; k++)
                        if (S[k] == mi->op[1].v || S[k] == mi->op[2].v)
                            x = 1;
                } else if (mi->nop >= 2 && o->vkind[mi->op[mi->nop - 1].v] == PX_R_PRED && strstr(mi->text, ".AND ")) {
                    /* (a comparison and-ed with a predicate: its last operand) */
                    char want[24];
                    sprintf(want, ", \1%d", mi->nop - 1);
                    tl = strlen(mi->text);
                    if (tl > 4 && !strcmp(mi->text + tl - 4, want))
                        for (k = 0; k < nS; k++)
                            if (S[k] == mi->op[mi->nop - 1].v)
                                x = 1;
                }
                for (k = 0; k < nS; k++)
                    if (S[k] == d) {
                        S[k] = S[--nS];
                        break;
                    }
                if (x && nS < 15)
                    S[nS++] = d;
            }
            if (!ok || e < 0 || !fm) {
                if (getenv("PX_IFCLOG") && e < 0 && j < ni && j - i < 40)
                    fprintf(stderr, "shortc: %d: stopped at %.40s (%d between; first: %s%d -> L%d; this: %s%d -> L%d, fall %d)\n", i, o->i[j].text, n,
                            br->gneg ? "!" : "", br->guard, br->target, o->i[j].gneg ? "!" : "", o->i[j].guard, o->i[j].target, o->i[j].fall);
                continue;
            }
            for (k = 0, x = 0; k < nS; k++)
                if (S[k] == o->i[e].guard)
                    x = 1;
            /* (the first comparison: ".AND" with PT as what it is and-ed with, and room for an operand) */
            tl = strlen(fm->text);
            if (gpr || !x || !strstr(fm->text, ".AND ") || tl < 5 || strcmp(fm->text + tl - 4, ", PT") || fm->nop >= PX_MAXOPS || fm->nop > 8 || tl + 2 >= PX_MTEXT) {
                /* (else: the second branch on "a AND b", a PLOP3 in front of it - where nothing between writes a
                   and what is written between is not read at the target) */
                int eg = o->i[e].guard;
                for (k = 0; k < nW && ok; k++)
                    if (W[k] == g || (lin[(size_t)lblk[labpos[br->target]] * lw + (W[k] >> 5)] >> (W[k] & 31) & 1))
                        ok = 0;
                if (ok && !getenv("PX_NOSHORTCP") && eg >= 0 && o->vkind[eg] == PX_R_PRED) {
                    struct px_minsn pm;
                    int nv2 = o->nv;
                    memset(&pm, 0, sizeof pm);
                    pm.guard = -1, pm.label = -1, pm.target = -1, pm.stmt = o->i[e].stmt;
                    strcpy(pm.text, "PLOP3.LUT \1" "0, PT, \1" "1, \1" "2, PT, 0x80, 0x8");
                    pm.nop = 3;
                    pm.op[0].v = nv2, pm.op[0].def = 1;
                    pm.op[1].v = g;
                    pm.op[2].v = eg;
                    o->vkind = (unsigned char *)realloc(o->vkind, (size_t)nv2 * 2 + 256);
                    o->vkind[nv2] = (unsigned char)PX_R_PRED;
                    o->nv = nv2 + 1;
                    o->i = (struct px_minsn *)realloc(o->i, ((size_t)o->ni * 2 + 256) * sizeof *o->i);
                    br = &o->i[i];
                    memmove(&o->i[e + 1], &o->i[e], (size_t)(o->ni - e) * sizeof *o->i);
                    o->i[e] = pm;
                    o->ni++;
                    o->i[e + 1].guard = nv2;
                    refs[br->target]--;
                    br->text[0] = 0;
                    br->nop = 0;
                    br->guard = -1;
                    br->target = -1;
                    br->gneg = 0;
                    nnew++;
                    if (getenv("PX_IFCLOG"))
                        fprintf(stderr, "shortc: %d: the second branch on a PLOP3 (%d between)\n", i, n);
                    break; /* (the places moved: the next round) */
                }
                if (getenv("PX_IFCLOG"))
                    fprintf(stderr, "shortc: %d: %s: %.40s\n", i, x ? "the first comparison's form" : "the second condition does not come of the first comparison", fm->text);
                continue;
            }
            for (k = 0; k < nW && ok; k++)
                if (lin[(size_t)lblk[labpos[br->target]] * lw + (W[k] >> 5)] >> (W[k] & 31) & 1)
                    ok = 0;
            if (!ok) {
                if (getenv("PX_IFCLOG"))
                    fprintf(stderr, "shortc: %d: what the comparisons write may be read at the branches' target\n", i);
                continue;
            }
            sprintf(fm->text + tl - 2, "\1%d", fm->nop);
            memset(&fm->op[fm->nop], 0, sizeof fm->op[0]);
            fm->op[fm->nop].v = g;
            fm->nop++;
            refs[br->target]--;
            br->text[0] = 0;
            br->nop = 0;
            br->guard = -1;
            br->target = -1;
            br->gneg = 0;
            nnew++;
            i = e - 1; /* (the second branch may be the first of the next pair) */
        }
        total += nnew;
        free(refs);
        free(labpos);
        free(lin);
        free(lblk);
        if (!nnew)
            break;
    }
    if (getenv("PX_IFCLOG"))
        fprintf(stderr, "ifc: %d pairs of branches to one place are one\n", total);
}

/* May the instruction stand under a guard g in place of a branch over it? */
/* An instruction under a guard of its own inside an arm (an if-conversion before this one): it may be taken if,
   without its guard, it could be (PX_NOIFCNEST). */
static int cl_conv(const struct px_minsn *mi, int g);
static int cl_nestok(const struct px_minsn *mi, int g)
{
    struct px_minsn t;
    if (mi->guard < 0 || mi->guard == g || getenv("PX_NOIFCNEST"))
        return 0;
    t = *mi;
    t.guard = -1;
    return cl_conv(&t, g);
}

/* the comparison of ISETP's text the other way round ("ISETP.LT.AND" -> "ISETP.GE.AND"), in place; 0: not one */
static int cl_isetp_not(char *t)
{
    static const char *const a[6] = {"EQ", "NE", "LT", "GE", "GT", "LE"};
    int k;
    if (strncmp(t, "ISETP.", 6))
        return 0;
    for (k = 0; k < 6; k++)
        if (!strncmp(t + 6, a[k], 2) && t[8] == '.') {
            memcpy(t + 6, a[k ^ 1], 2);
            return 1;
        }
    return 0;
}

static int cl_conv(const struct px_minsn *mi, int g)
{
    int k;
    if (mi->guard >= 0 || mi->target >= 0 || mi->label >= 0 || strchr(mi->text, '%'))
        return 0;
    if (!(plain(mi) || (!px_isel_safe && !getenv("PX_IFCPLAIN") && cl_pure(mi)) || (!strncmp(mi->text, "LD", 2) && strncmp(mi->text, "LDSM", 4)) ||
          (!strncmp(mi->text, "ST", 2) && strncmp(mi->text, "STAS", 4)) || (!strncmp(mi->text, "RED", 3) && !getenv("PX_NOIFCRED"))))
        return 0;
    for (k = 0; k < mi->nop; k++)
        if (mi->op[k].v == g && mi->op[k].def)
            return 0;
    return 1;
}

/* How far ahead of the first instruction not placed cl_reorder looks, for the stretch that begins at
   instruction a: 3 (PX_SCHEDVW; PX_SCHEDVWR=a-b:w - w for the stretches that begin on lines a to b). */
static int cl_reach(const struct px_mfunc *o, int a)
{
    const char *e = getenv("PX_SCHEDVWR");
    int win = getenv("PX_SCHEDVW") ? atoi(getenv("PX_SCHEDVW")) : px_isel_reach ? px_isel_reach : 3;
    if (e && strchr(e, '-') && strchr(e, ':')) {
        int st = o->i[a].stmt;
        long ln = st >= 0 && st < o->f->nst ? o->f->st[st].line : -1;
        if (ln >= atol(e) && ln <= atol(strchr(e, '-') + 1))
            win = atoi(strchr(e, ':') + 1);
    }
    return win;
}

/* The order within a straight line, before the registers are assigned (no machine register is in the way
   yet): an instruction that only computes is put as long after the ones whose results it reads as the
   stretch allows, with other chains' instructions in between; loads and stores keep their order among
   themselves; anything else ends the stretch. PX_SCHEDV=1 is the first form of it (places for cycles, 40
   ahead: 4% off the stem kernel's time, 12% onto the fp4 wgrad kernel's); the default, 3, goes by the
   scheduler's distances and looks 3 ahead (5% and 2% off); PX_NOSCHEDV: the order as selected. */
static int cl_rokind(const struct px_minsn *mi)
{
    static const char *const mem[] = {"LDS", "STS", "LDG", "STG", "LD", "ST", "LDC", 0};
    char m[40];
    int k, n = 0;
    const char *p = mi->text;
    /* (a matrix product only computes with registers: it is placed as the others are - it ended the stretch, so
       the address arithmetic and the loads of scales around each group of products stayed where they were
       selected. Its operands are the members of its packs, up to 18. PX_NOSCHEDMMA) */
    int mma = (!strncmp(p, "OMMA", 4) || !strncmp(p, "HMMA", 4) || !strncmp(p, "QMMA", 4) || !strncmp(p, "IMMA", 4)) && !strchr(p, '[') && !getenv("PX_NOSCHEDMMA");
    if (!*p || mi->target >= 0 || mi->label >= 0 || mi->nop > (mma ? PX_MAXOPS : 9) || strchr(mi->text, '%') || strstr(mi->text, "RZ, [RZ]"))
        return 0;
    if (plain(mi) || mma)
        return 1;
    /* (the three-term sums cl_iadd3 makes - IADD3 R, PT, PT, R, R, R, no carry in or out - compute with registers
       alone: they ended the stretch, as plain() does not take IADD3, and the loads of each element of nwc's fully
       unrolled mx4 staging (wgq: one such sum in each address) stayed behind the stores of the element before:
       25 cycles from each load to its use, ptxas 223, the kernel 1.9 times ptxas' time. PX_NOSCHEDI3) */
    if (!strncmp(p, "IADD3 ", 6) && strstr(p, ", PT, PT, ") && !strchr(p, '%') && !strchr(p, '[') && !strstr(p, "UR") && mi->nop <= 4 &&
        mi->guard < 0 && !getenv("PX_NOSCHEDI3"))
        return 1;
    /* (a read of the thread's or block's index is a value like another: mcc reads %tid.x again in each stretch
       of nwc's staging code, and the S2R ended the straight line there, so the loads of one group of a
       fully unrolled staging sequence could not go before the stores of the group before. Only with PX_SCHEDS2R:
       with it and cl_fold's sums of products, nwc's act_quant test (mx4+sr gn 4->80->24, bf16) had a wrong weight
       gradient, and an illegal address with PX_SCHEDV=3 - not found yet) */
    if (!strncmp(p, "S2R ", 4) && (strstr(p, "SR_TID") || strstr(p, "SR_CTAID")) && getenv("PX_SCHEDS2R"))
        return 1;
    /* (one that only computes with registers of 64 bits - IADD.64, IMAD.WIDE, SEL.64, MOV.64 - is placed
       like the others, each such register as a whole: they ended the stretch, and what makes addresses - a
       64-bit product is three instructions that wait for each other - stood in the order selected, four
       and five cycles between each two. PX_NOSCHEDW) */
    if (!getenv("PX_NOSCHEDW")) {
        plain_wide = 1;
        k = plain(mi);
        plain_wide = 0;
        if (k)
            return 3;
    }
    while (*p && *p != ' ' && *p != '.' && n < 39)
        m[n++] = *p++;
    m[n] = 0;
    for (k = 0; mem[k]; k++)
        if (!strcmp(m, mem[k]))
            return 2;
    /* (LDSM is a load like the others: it ended the stretch, so each group of matrix products waited for the
       LDSM right in front of it - 4% of the forward conv kernel of nwc. PX_NOSCHEDLDSM) */
    if (!strcmp(m, "LDSM") && !getenv("PX_NOSCHEDLDSM"))
        return 2;
    return 0;
}

struct cl_ru {
    int n;
    int u[40];           /* units */
    unsigned char d[40]; /* 1 read, 2 written, 3 both */
};

static int cl_clash(const struct cl_ru *a, const struct cl_ru *b)
{
    int i, j;
    for (i = 0; i < a->n; i++)
        for (j = 0; j < b->n; j++)
            if (a->u[i] == b->u[j] && ((a->d[i] | b->d[j]) & 2))
                return 1;
    return 0;
}

/* The register clashes of the stretch a .. b as a graph (what cl_clash says of every pair, by units): for each
   instruction how many before it it clashes with directly - the last write of a unit it reads or writes, the reads
   of a unit since its last write where it writes it - and the instructions after it that wait so for it. An
   instruction none of whose predecessors is left may go: as cl_clash against every one before it not placed, in
   time linear in the stretch. *np, *sh (n + 1 starts) and *sl are malloc'ed, indexed from a. */
static void cl_clashdag(const struct cl_ru *ru, int a, int b, int **np, int **sh, int **sl)
{
    int n = b - a, i, x, mu = 0, ne = 0, cap = 4 * n + 16, *lastw, *rh, *pool, np2 = 0, pcap = 4 * n + 16, *ef, *et, *cnt;
    for (i = a; i < b; i++)
        for (x = 0; x < ru[i].n; x++)
            if (ru[i].u[x] + 1 > mu)
                mu = ru[i].u[x] + 1;
    lastw = (int *)malloc(((size_t)mu + 1) * 2 * sizeof(int));
    rh = lastw + mu + 1;
    for (x = 0; x <= mu; x++)
        lastw[x] = -1, rh[x] = -1;
    pool = (int *)malloc((size_t)pcap * 2 * sizeof(int));
    ef = (int *)malloc((size_t)cap * 2 * sizeof(int));
    et = ef + cap;
#define CD_EDGE(f_, t_) do { if (ne == cap) { int *n2_ = (int *)malloc((size_t)cap * 4 * sizeof(int)); memcpy(n2_, ef, (size_t)ne * sizeof(int)); \
        memcpy(n2_ + 2 * cap, et, (size_t)ne * sizeof(int)); free(ef); ef = n2_; et = n2_ + 2 * cap; cap *= 2; } ef[ne] = (f_); et[ne++] = (t_); } while (0)
    for (i = a; i < b; i++)
        for (x = 0; x < ru[i].n; x++) {
            int u = ru[i].u[x], d = ru[i].d[x], q;
            if (u < 0)
                continue;
            if (lastw[u] >= 0 && lastw[u] != i)
                CD_EDGE(lastw[u], i);
            if (d & 2) {
                for (q = rh[u]; q >= 0; q = pool[2 * q + 1])
                    if (pool[2 * q] != i)
                        CD_EDGE(pool[2 * q], i);
                rh[u] = -1;
                lastw[u] = i;
            } else {
                if (np2 == pcap) {
                    int *p2 = (int *)malloc((size_t)pcap * 4 * sizeof(int));
                    memcpy(p2, pool, (size_t)np2 * 2 * sizeof(int));
                    free(pool);
                    pool = p2;
                    pcap *= 2;
                }
                pool[2 * np2] = i, pool[2 * np2 + 1] = rh[u], rh[u] = np2++;
            }
        }
#undef CD_EDGE
    *np = (int *)calloc((size_t)n + 1, sizeof(int));
    *sh = (int *)calloc((size_t)n + 2, sizeof(int));
    *sl = (int *)malloc(((size_t)ne + 1) * sizeof(int));
    cnt = (int *)calloc((size_t)n + 1, sizeof(int));
    for (x = 0; x < ne; x++)
        (*np)[et[x] - a]++, (*sh)[ef[x] - a + 1]++;
    for (i = 0; i < n; i++)
        (*sh)[i + 1] += (*sh)[i];
    for (x = 0; x < ne; x++)
        (*sl)[(*sh)[ef[x] - a] + cnt[ef[x] - a]++] = et[x];
    free(cnt);
    free(ef);
    free(pool);
    free(lastw);
}

/* cl_reorder's count of the registers alive (units of registers that are not predicates) as a stretch is placed:
   rem the reads of each unit not yet placed, live whether it holds a value, lout whether one is wanted after the
   stretch. cl_pstep places i; cl_pinc says by how much placing it would raise the count. */
static void cl_pstep(const struct cl_ru *r, int *rem, unsigned char *live, const unsigned char *lout,
                     const unsigned char *isreg, int *cur, unsigned char *hu, int far, int *hc)
{
    int x, u;
    for (x = 0; x < r->n; x++)
        if (r->d[x] & 1)
            rem[r->u[x]]--;
    for (x = 0; x < r->n; x++) {
        u = r->u[x];
        if ((r->d[x] & 1) && rem[u] <= 0 && !lout[u] && live[u]) {
            live[u] = 0;
            *cur -= isreg[u];
            if (hu && hu[u])
                hu[u] = 0, *hc -= isreg[u];
        }
    }
    for (x = 0; x < r->n; x++) {
        u = r->u[x];
        if ((r->d[x] & 2) && !live[u] && (rem[u] > 0 || lout[u])) {
            live[u] = 1;
            *cur += isreg[u];
            if (hu && far && !hu[u])
                hu[u] = 1, *hc += isreg[u];
        }
    }
}

static int cl_pinc(const struct cl_ru *r, const unsigned char *live, const unsigned char *isreg)
{
    int x, d = 0;
    for (x = 0; x < r->n; x++)
        if ((r->d[x] & 2) && !live[r->u[x]])
            d += isreg[r->u[x]];
    return d;
}

/* The memory a load or store of cl_reorder's names: 1 a load from shared memory (LDS, LDSM), 2 a store to it, 3 a
   load from global memory, 4 a store to it, 5 a load of a constant, 6 anything else (LD, ST: any space). */
static int cl_mspace(const char *t)
{
    if (!strncmp(t, "LDS", 3))
        return 1;
    if (!strncmp(t, "STS", 3))
        return 2;
    if (!strncmp(t, "LDG", 3) && strncmp(t, "LDGSTS", 6) && strncmp(t, "LDGDEPBAR", 9))
        return 3;
    if (!strncmp(t, "STG", 3))
        return 4;
    if (!strncmp(t, "LDC", 3))
        return 5;
    return 6;
}

/* whether a later memory instruction of space b may go before an earlier one of space a: two loads, a constant, or
   shared memory against global memory (the two do not meet: what the thread wrote to one it does not read from
   the other) */
static int cl_mswap(int a, int b)
{
    int la = a == 1 || a == 3 || a == 5, lb = b == 1 || b == 3 || b == 5;
    if (a == 6 || b == 6)
        return la && lb && a != 6 && b != 6;
    if (la && lb)
        return 1;
    if (a == 5 || b == 5)
        return 1;
    return (a <= 2) != (b <= 2);
}

/* A branch to where it would go on anyway ("@p bra L; L:", what is left of an if whose arm is gone) is none: kept,
   it parts the warp's threads at no place where they meet again, and a full-mask SHFL after it read the other part's
   lanes as 0 (pxgen's c1015, c2133: ptxas has no branch there). Once in cleanup's branch section and once at its end:
   an arm cleanup's rounds empty (a write read by nothing: pxgen's c2133 reduced again, own 00000000) leaves one too. */
static void cl_brnext(struct px_mfunc *o)
{
    int i, j, k, n = 0;
    for (i = 0, k = 0; i < o->ni; i++) {
        struct px_minsn *a = &o->i[i];
        if (!strcmp(a->text, "BRA") && a->target >= 0 && !a->fall) {
            for (j = i + 1; j < o->ni && o->i[j].label != a->target && !o->i[j].text[0] && o->i[j].target < 0; j++)
                ;
            if (j < o->ni && o->i[j].label == a->target) {
                n++;
                a->text[0] = 0;
                a->target = -1;
                a->guard = -1;
                if (a->label < 0 && k)
                    continue; /* (goes; one holding a label stays, empty) */
            }
        }
        o->i[k++] = *a;
    }
    o->ni = k;
    if (n && getenv("PX_BRNEXTLOG"))
        fprintf(stderr, "brnext: %d branches to the next instruction\n", n);
}

/* A label no branch names any more (the branches if-conversion took away left theirs) is no label: it ended the
   straight lines that cl_reorder orders and px_ra's blocks, and the loads of nwc's staging loops, guarded now,
   stayed each behind its own. PX_NODEADLAB. */
static void cl_deadlab(struct px_mfunc *o)
{
    int i, k, n = 0;
    unsigned char *ref;
    if (getenv("PX_NODEADLAB") || o->ni < 2)
        return;
    ref = (unsigned char *)calloc((size_t)o->nlab + 1, 1);
    for (i = 0; i < o->ni; i++)
        if (o->i[i].target >= 0 && o->i[i].target < o->nlab)
            ref[o->i[i].target] = 1;
    for (i = 0, k = 0; i < o->ni; i++) {
        struct px_minsn *mi = &o->i[i];
        if (mi->label >= 0 && mi->label < o->nlab && !ref[mi->label]) {
            mi->label = -1;
            n++;
            if (!mi->text[0])
                continue;
        }
        o->i[k++] = *mi;
    }
    o->ni = k;
    /* (and a comparison with 0 names RZ, as ptxas writes it: "ISETP.GE.AND P0, PT, R2, 0x0, P0" is a shape the
       scheduler's table has no readers of, and it drained - stall 15 - where the one with RZ is counted.
       PX_NOISETPRZ) */
    for (i = 0; i < o->ni && !getenv("PX_NOISETPRZ"); i++) {
        char *t = o->i[i].text, *q;
        if (!strncmp(t, "ISETP.", 6) && (q = strstr(t, ", 0x0, ")) != 0) {
            memcpy(q, ", RZ", 4);
            memmove(q + 4, q + 5, strlen(q + 5) + 1);
        }
    }
    if (getenv("PX_DEADLABLOG"))
        fprintf(stderr, "deadlab: %d labels no branch names\n", n);
    free(ref);
}

/* A list scheduler for a straight line (PX_SCHEDV=4, cl_reorder's stretches), with the registers it keeps alive
   counted. The order of the stretch is made a cycle at a time: of the instructions whose producers are all
   placed, the one whose result is waited for longest (the longest way from it to the stretch's end, by latencies)
   goes first among those that could issue now; when none can, the one that can soonest. A load from global
   memory counts PX_LS_LATG cycles (400), from shared memory PX_LS_LATS (30): the loads of a whole staging
   sequence go out together, as ptxas has them, where cl_reorder's window of 64 left nwc's eight groups of eight
   each waiting for memory alone. What keeps it from opening everything at once is the count of 32-bit registers
   alive: past the limit (what px_ra may name less PX_LS_MARGIN, 8, and a fourth less again where px_compile tries
   without hoisting), only what closes as many as it opens goes, the soonest that can issue first - a load's reader
   waits for it rather than another load going out. Predicates the same, with 6. A unit (32 bits of a register) is
   alive at a time when the next access to it not yet placed reads it, or there is none and it is alive after the
   stretch (cl_livein). The order among the accesses of a unit that write is kept, as is that of loads and stores
   that may meet (cl_mswap). */
struct ls_e {
    int fr, to, lat, nx;
};

static int ls_lat(const struct px_minsn *mi, int msp, int w, int kd)
{
    static int latg = -1, lats = -1, gen = -1;
    if (latg < 0 || gen != px_env_gen) {
        gen = px_env_gen;
        latg = getenv("PX_LS_LATG") ? atoi(getenv("PX_LS_LATG")) : 400;
        lats = getenv("PX_LS_LATS") ? atoi(getenv("PX_LS_LATS")) : 30;
    }
    if (msp == 3)
        return latg;
    if (msp == 1)
        return lats;
    if (msp == 5)
        return w > 12 ? w : 12;
    if (msp)
        return w > 20 ? w : 20;
    if (kd == SS_K_BARRIER && !strncmp(mi->text, "S2R", 3))
        return w > 20 ? w : 20;
    return w < 1 ? 1 : w;
}


/* Which units (cl_op's) are alive after each block, any write ending what was there (a guarded write and its
   complement, @p LDG r and @!p MOV r, 0, are the one value they make between them): for cl_lsched's count, where
   cl_livein's, a register written by parts or under a guard alive from the function's start, made a thousand of
   them alive across nwc's fp8 weight gradient kernel. The blocks as cl_livein makes them. */
static unsigned *cl_ulive(const struct px_mfunc *o, const struct cl *c, int **blkp, int *nbp)
{
    int ni = o->ni, w = (c->nu + 31) / 32 + 1, nb = 0, i, k, b, ch, u;
    int *blk = (int *)malloc(((size_t)ni + 1) * sizeof(int)), *last, *lab2blk;
    unsigned *in, *out, *gen, *kill;
    for (i = 0; i < ni; i++) {
        if (i && (o->i[i].label >= 0 || o->i[i - 1].target >= 0 || !strcmp(o->i[i - 1].text, "EXIT")))
            nb++;
        blk[i] = nb;
    }
    nb = ni ? nb + 1 : 0;
    last = (int *)malloc(((size_t)nb + 1) * sizeof(int));
    lab2blk = (int *)malloc(((size_t)o->nlab + 1) * sizeof(int));
    for (i = 0; i < o->nlab; i++)
        lab2blk[i] = -1;
    for (i = 0; i < ni; i++) {
        last[blk[i]] = i;
        if (o->i[i].label >= 0 && o->i[i].label < o->nlab)
            lab2blk[o->i[i].label] = blk[i];
    }
    in = (unsigned *)calloc(((size_t)4 * nb + 1) * (size_t)w, sizeof(unsigned));
    out = in + (size_t)nb * w, gen = out + (size_t)nb * w, kill = gen + (size_t)nb * w;
#define UL_BIT(set, bb, v) ((set)[(size_t)(bb) * w + ((v) >> 5)] >> ((v) & 31) & 1)
#define UL_SET(set, bb, v) ((set)[(size_t)(bb) * w + ((v) >> 5)] |= 1u << ((v) & 31))
    for (i = 0; i < ni; i++) {
        const struct px_minsn *mi = &o->i[i];
        int pl = cl_rokind(mi) == 1, u0, n, use, def;
        b = blk[i];
        if (mi->guard >= 0 && !UL_BIT(kill, b, c->ub[mi->guard]))
            UL_SET(gen, b, c->ub[mi->guard]);
        for (k = 0; k < mi->nop; k++) {
            cl_op(c, mi, pl, k, &u0, &n, &use, &def);
            if (use)
                for (u = u0; u < u0 + n; u++)
                    if (!UL_BIT(kill, b, u))
                        UL_SET(gen, b, u);
        }
        for (k = 0; k < mi->nop; k++) {
            cl_op(c, mi, pl, k, &u0, &n, &use, &def);
            if (def)
                for (u = u0; u < u0 + n; u++)
                    UL_SET(kill, b, u);
        }
    }
    do {
        ch = 0;
        for (b = nb; b-- > 0;) {
            const struct px_minsn *mi = &o->i[last[b]];
            int uncond = (mi->target >= 0 || !strcmp(mi->text, "EXIT")) && mi->guard < 0 && !mi->fall, tg = mi->target >= 0 && mi->target < o->nlab ? lab2blk[mi->target] : -1;
            if (!uncond && b + 1 < nb)
                for (k = 0; k < w; k++)
                    out[(size_t)b * w + k] |= in[(size_t)(b + 1) * w + k];
            if (tg >= 0)
                for (k = 0; k < w; k++)
                    out[(size_t)b * w + k] |= in[(size_t)tg * w + k];
            for (k = 0; k < w; k++) {
                unsigned x = gen[(size_t)b * w + k] | (out[(size_t)b * w + k] & ~kill[(size_t)b * w + k]);
                if (x != in[(size_t)b * w + k]) {
                    in[(size_t)b * w + k] = x;
                    ch = 1;
                }
            }
        }
    } while (ch);
#undef UL_BIT
#undef UL_SET
    free(last);
    free(lab2blk);
    *blkp = blk;
    *nbp = nb;
    return in;
}

static int ls_alive(const int *acc, const int *acs, const int *aen, const int *ust, const unsigned char *done, const unsigned char *liveo,
                    const unsigned char *pre, int u, int skip)
{
    /* (a unit nothing before the stretch wrote is not alive before its first write here: written by halves, a
       64-bit register is alive by cl_livein from the function's start) */
    int q, placed = ust[u] > acs[u];
    for (q = ust[u]; q < aen[u]; q++) {
        int j = acc[q] >> 2;
        if (done[j] || j == skip) {
            placed = 1;
            continue;
        }
        return (placed || pre[u]) && (acc[q] & 1);
    }
    return (placed || pre[u]) && liveo[u];
}

static int cl_ls_pover; /* the last cl_lsched kept more predicates alive than its limit */
static int cl_ls_sel;   /* the most registers the last cl_lsched's stretch keeps alive in the order selected */

static int cl_lsched(struct px_mfunc *o, const struct cl *c, int a, int b, const unsigned char *kind, const unsigned char *msp,
                      const struct cl_ru *ru, const struct ss_gi *gi, const unsigned char *sok, const unsigned char *liveo,
                      const unsigned char *pre, int rlim, struct px_minsn *out)
{
    int n = b - a, i, j, k, x, ne = 0, cape = 4 * n + 64, nu = c->nu, t, clk = 0, pr = 0, pp = 0, plimp = getenv("PX_LS_PLIM") ? atoi(getenv("PX_LS_PLIM")) : 6, lscc = getenv("PX_LSCC") ? atoi(getenv("PX_LSCC")) : getenv("PX_NOLSCC") ? 0 : 1, lsccp = !getenv("PX_LSCCP") || atoi(getenv("PX_LSCCP")) != 0, mxr = 0, mxp = 0, ncr = 0, ncp = 0;
    struct ls_e *e = (struct ls_e *)malloc((size_t)cape * sizeof *e);
    int *rdy = 0, nrdy = 0, ri;
    int *head = (int *)malloc((size_t)(6 * n + 6) * sizeof(int)), *npred = head + n + 1, *est = npred + n + 1, *hgt = est + n + 1;
    int *lastw = (int *)malloc((size_t)(3 * nu + 3) * sizeof(int)), *nxa = lastw + nu + 1, *ucnt = nxa + nu + 1;
    int *rd = 0, nrd = 0, caprd = 0, *rdh = (int *)malloc((size_t)(nu + 1) * sizeof(int)), *mem = (int *)malloc((size_t)(n + 1) * sizeof(int)), nmem = 0;
    int *acc, *acs, *ust, nacc = 0, *pst, *pls, *cone, *pfr, nld = 0, ild = 0, tgt = -1, *stk, rsoft, lsk = getenv("PX_LS_K") ? atoi(getenv("PX_LS_K")) : 8, lsrc = !getenv("PX_LS_HGT");
    unsigned char *done = (unsigned char *)calloc((size_t)n + 1, 1), *isp = (unsigned char *)calloc((size_t)nu + 1, 1);
    unsigned char *a0v = (unsigned char *)malloc((size_t)nu + 1), *dcv = (unsigned char *)calloc((size_t)n + 1, 1);
    int *dcr = (int *)malloc(((size_t)n + 1) * 2 * sizeof(int)), *dcp = dcr + n + 1;
    int *a0s = (int *)calloc((size_t)nu + 1, sizeof(int)), lstrace = getenv("PX_LSTRACE") != 0;
    int v;
    for (v = 0; v < o->nv; v++)
        if (o->vkind[v] == PX_R_PRED)
            for (k = 0; k < cl_width(o->vkind[v]); k++)
                isp[c->ub[v] + k] = 1;
    rsoft = rlim - (getenv("PX_LS_SOFT") ? atoi(getenv("PX_LS_SOFT")) : 16);
    for (i = 0; i < n; i++)
        head[i] = -1, npred[i] = 0, est[i] = 0;
    for (k = 0; k < nu; k++)
        lastw[k] = -1, rdh[k] = -1, ucnt[k] = 0;
#define LS_EDGE(f_, t_, l_)                                                                                            \
    do {                                                                                                               \
        if (ne == cape) {                                                                                              \
            cape *= 2;                                                                                                 \
            e = (struct ls_e *)realloc(e, (size_t)cape * sizeof *e);                                                   \
        }                                                                                                              \
        e[ne].fr = (f_), e[ne].to = (t_), e[ne].lat = (l_), e[ne].nx = head[f_], head[f_] = ne++, npred[t_]++;                          \
    } while (0)
    /* the edges, in the order selected: per unit its last writer and the readers since */
    for (j = 0; j < n; j++) {
        const struct cl_ru *r = &ru[a + j];
        if (kind[a + j] == 2) {
            for (x = 0; x < nmem; x++)
                if (!cl_mswap(msp[a + mem[x]], msp[a + j]))
                    LS_EDGE(mem[x], j, 0);
            mem[nmem++] = j;
        }
        for (x = 0; x < r->n; x++) {
            int u = r->u[x], d = r->d[x];
            ucnt[u]++;
            nacc++;
            if ((d & 1) && lastw[u] >= 0 && lastw[u] != j) {
                int p = lastw[u], w = 5, kd = 0;
                if ((sok[a + p] & 1) && (sok[a + j] & 1))
                    w = ss_gap_pair(&gi[a + p], &gi[a + j], &kd);
                else if (kind[a + p] == 2)
                    kd = SS_K_BARRIER;
                LS_EDGE(p, j, ls_lat(&o->i[a + p], msp[a + p], w, kd));
            }
            if (d & 2) {
                int q;
                if (lastw[u] >= 0 && lastw[u] != j)
                    LS_EDGE(lastw[u], j, 1);
                for (q = rdh[u]; q >= 0; q = rd[2 * q + 1])
                    if (rd[2 * q] != j)
                        LS_EDGE(rd[2 * q], j, 0);
                rdh[u] = -1;
                lastw[u] = j;
            } else {
                if (nrd == caprd) {
                    caprd = caprd ? 2 * caprd : 1024;
                    rd = (int *)realloc(rd, (size_t)caprd * 2 * sizeof(int));
                }
                rd[2 * nrd] = j, rd[2 * nrd + 1] = rdh[u], rdh[u] = nrd++;
            }
        }
    }
    /* each unit's accesses in order: acs[u] .. acs[u + 1], ust[u] the first not placed */
    acs = (int *)malloc((size_t)(2 * nu + 2) * sizeof(int));
    ust = acs + nu + 1;
    acc = (int *)malloc((size_t)(nacc + 1) * sizeof(int));
    for (k = 0, x = 0; k < nu; k++)
        acs[k] = x, x += ucnt[k], ust[k] = acs[k], ucnt[k] = 0;
    acs[nu] = x;
    for (j = 0; j < n; j++)
        for (x = 0; x < ru[a + j].n; x++) {
            int u = ru[a + j].u[x], f = ru[a + j].d[x] == 1 ? 1 : 2;
            if (ucnt[u] && acc[acs[u] + ucnt[u] - 1] >> 2 == j)
                acc[acs[u] + ucnt[u] - 1] |= f;
            else
                acc[acs[u] + ucnt[u]++] = j * 4 + f;
        }
    for (k = 0; k < nu; k++)
        ucnt[k] += acs[k]; /* (now where the unit's accesses end) */
#define LS_ALIVE(u_, skip_) ls_alive(acc, acs, ucnt, ust, done, liveo, pre, (u_), (skip_))
    /* the longest way on */
    for (i = n - 1; i >= 0; i--) {
        int h = 1;
        for (x = head[i]; x >= 0; x = e[x].nx)
            if (e[x].lat + hgt[e[x].to] > h)
                h = e[x].lat + hgt[e[x].to];
        hgt[i] = h;
    }
    /* (the producers of each, for the cone of a load) */
    pst = (int *)calloc((size_t)(4 * n + 4), sizeof(int));
    pls = pst + n + 1;
    cone = pls + n + 1;
    for (x = 0; x < ne; x++)
        pst[e[x].to + 1]++;
    for (i = 0; i < n; i++)
        pst[i + 1] += pst[i];
    for (i = 0; i <= n; i++)
        pls[i] = pst[i];
    pfr = (int *)malloc(((size_t)ne + 1) * sizeof(int));
    for (x = 0; x < ne; x++)
        pfr[pls[e[x].to]++] = e[x].fr;
    for (i = 0; i <= n; i++)
        pls[i] = 0;
    for (i = 0, nld = 0; i < n; i++)
        if (msp[a + i] == 3 || (msp[a + i] == 1 && !getenv("PX_LS_NOSHCONE")))
            pls[nld++] = i;
    for (k = 0; k < nu; k++)
        if (LS_ALIVE(k, -1)) {
            if (isp[k])
                pp++;
            else
                pr++;
        }
    {
        /* (the most alive in the order selected: cl_ls_sel) */
        int p0 = pr, m0 = pr, q0;
        for (q0 = 0; q0 < n; q0++) {
            for (x = 0; x < ru[a + q0].n; x++) {
                int u = ru[a + q0].u[x], y, dup = 0;
                for (y = 0; y < x; y++)
                    dup |= ru[a + q0].u[y] == u;
                if (!dup && !isp[u])
                    p0 += LS_ALIVE(u, q0) - LS_ALIVE(u, -1);
            }
            done[q0] = 1;
            for (x = 0; x < ru[a + q0].n; x++) {
                int u = ru[a + q0].u[x];
                while (ust[u] < ucnt[u] && done[acc[ust[u]] >> 2])
                    ust[u]++;
            }
            if (p0 > m0)
                m0 = p0;
        }
        memset(done, 0, (size_t)n);
        for (k = 0; k < nu; k++)
            ust[k] = acs[k];
        cl_ls_sel = m0;
        if (getenv("PX_LSLOG"))
            fprintf(stderr, "lsched: stretch %d (%d): as selected most %d\n", a, n, m0);
    }
    if (getenv("PX_LSLOG")) {
        int lo_ = 0;
        for (k = 0; k < nu; k++)
            lo_ += liveo[k] && !isp[k];
        fprintf(stderr, "lsched: stretch %d (%d): %d alive at the start, %d after\n", a, n, pr, lo_);
    }
    /* (the ones not placed whose predecessors all are, in order: the candidates, without a pass over all n for each
       place - that pass was a tenth of cl_reorder's time in stretches of thousands) */
    rdy = (int *)malloc(((size_t)n + 1) * sizeof(int));
    for (i = 0; i < n; i++)
        if (!npred[i])
            rdy[nrdy++] = i;
    for (t = 0; t < n; t++) {
        int best = -1, bd = 0, bdp = 0, bover = 0, bnow = 0, crit = pr >= rlim || pp >= plimp, bcone = 0;
        /* (the first load not placed, and what it waits for: placed in the order selected, ahead of the rest,
           while the registers are below the soft limit - one load's address after the other's, where the
           longest way first began every chain of address arithmetic at once) */
        while (ild < nld && done[pls[ild]])
            ild++;
        if (ild < nld && pls[ild] != tgt) {
            int sp = 0, q;
            tgt = pls[ild];
            stk = cone + n + 1;
            for (i = 0; i < n; i++)
                cone[i] = 0;
            for (q = ild; q < nld && q < ild + lsk; q++) {
                if (done[pls[q]] || cone[pls[q]])
                    continue;
                cone[pls[q]] = 1;
                stk[sp++] = pls[q];
                while (sp) {
                    int y = stk[--sp];
                    for (x = pst[y]; x < pst[y + 1]; x++)
                        if (!done[pfr[x]] && !cone[pfr[x]]) {
                            cone[pfr[x]] = 1;
                            stk[sp++] = pfr[x];
                        }
                }
            }
        } else if (ild >= nld)
            tgt = -1;
        if (pr >= rlim && !ncr && getenv("PX_LSDUMP")) {
            /* (what is alive when the limit is first met: by the instruction that wrote it last) */
            int y;
            fprintf(stderr, "lsdump: stretch %d at %d of %d, %d alive:\n", a, t, n, pr);
            for (k = 0; k < nu; k++)
                if (!isp[k] && LS_ALIVE(k, -1)) {
                    int lw2 = -1;
                    for (y = acs[k]; y < ucnt[k]; y++)
                        if (done[acc[y] >> 2] && (acc[y] & 2))
                            lw2 = acc[y] >> 2;
                    fprintf(stderr, "  u%d %s\n", k, lw2 >= 0 ? o->i[a + lw2].text : "(before)");
                }
        }
        ncr += pr >= rlim;
        ncp += pp >= plimp;
        for (ri = 0; ri < nrdy; ri++) {
            int dr = 0, dp = 0, over, now, better, ic;
            i = rdy[ri];
            if (done[i] || npred[i])
                continue;
            /* (what placing i opens, dr and dp, kept until a unit of i changes: only placing an instruction that names one
               of its units does - ls_alive reads that unit's accesses, its ust and their done alone) */
            if (dcv[i]) {
                dr = dcr[i], dp = dcp[i];
                goto have_d;
            }
            for (x = 0; x < ru[a + i].n; x++) {
                int u = ru[a + i].u[x], y, dup = 0, d0, d1;
                for (y = 0; y < x; y++)
                    if (ru[a + i].u[y] == u)
                        dup = 1;
                if (dup)
                    continue;
                /* (d0 is the same for every candidate this step: once per unit and step; d1 is d0 where the first access not
                   placed is not i's - ls_alive was 3.4% of own SASS's time) */
                if (a0s[u] != t + 1)
                    a0v[u] = (unsigned char)LS_ALIVE(u, -1), a0s[u] = t + 1;
                d0 = a0v[u];
                if (ust[u] < ucnt[u] && !done[acc[ust[u]] >> 2] && (acc[ust[u]] >> 2) != i)
                    d1 = d0;
                else
                    d1 = LS_ALIVE(u, i);
                if (isp[u])
                    dp += d1 - d0;
                else
                    dr += d1 - d0;
            }
            dcr[i] = dr, dcp[i] = dp, dcv[i] = 1;
        have_d:
            over = (dr > 0 && pr + dr > rlim) || (dp > 0 && pp + dp > plimp);
            now = est[i] <= clk;
            /* (at the limit: what opens least, then the order selected - which closes what it opened before it
               opens more; by the longest way, every chain of address arithmetic was begun at once) */
            /* 2: in the cone and can issue now; 1: closes as much as it opens and can issue now (fills the wait);
               0: the rest */
            ic = tgt >= 0 && !over && now && cone[i] && pr + (dr > 0 ? dr : 0) <= rsoft ? 2 : !lsrc && tgt >= 0 && now && dr + dp <= 0 ? 1 : 0;
            if (best < 0)
                better = 1;
            else if (crit) {
                int ci = dr + (dp > 0 && pp + dp > plimp ? 64 : dp), cb = bd + (bdp > 0 && pp + bdp > plimp ? 64 : bdp);
                /* (at the predicate limit, what the first load not placed waits for (its cone) counts one register
                   less (PX_LSCC=n: n; PX_NOLSCC: not; PX_LSCCP=0: at any limit): without it the bounds checks waited
                   for a predicate while every staging load's address arithmetic went out ahead of them - a 56x56 bf16
                   dconv's stretch of 3504 instructions held 390 registers (limit 110), 369 LDL, 22 with it) */
                if (lscc && tgt >= 0 && (!lsccp || pp >= plimp)) {
                    ci -= cone[i] ? lscc : 0;
                    cb -= cone[best] ? lscc : 0;
                }
                better = ci < cb;
            } else if (ic != bcone)
                better = ic > bcone;
            else if (ic == 2)
                better = i < best;
            else if (ic == 1)
                better = hgt[i] > hgt[best];
            else if (lsrc) {
                /* (otherwise the order selected, of what can issue now; else what can soonest) */
                if (over != bover)
                    better = !over;
                else if (now != bnow)
                    better = now;
                else if (now)
                    better = i < best;
                else
                    better = est[i] < est[best] || (est[i] == est[best] && i < best);
            } else if (tgt >= 0 && !over && !bover && (cone[i] != 0) != (cone[best] != 0) && pr <= rsoft)
                better = cone[i] && est[i] <= est[best] + 2;
            else if (over != bover)
                better = !over;
            else if (over)
                better = dr + dp < bd + bdp;
            else if (now != bnow)
                better = now;
            else if (now)
                better = hgt[i] > hgt[best];
            else
                better = est[i] < est[best] || (est[i] == est[best] && hgt[i] > hgt[best]);
            if (better)
                best = i, bd = dr, bdp = dp, bover = over, bnow = now, bcone = ic;
        }
        if (best < 0)
            break; /* (cannot be: the edges go forward) */
        done[best] = 1;
        for (ri = 0; ri < nrdy && rdy[ri] != best; ri++)
            ;
        if (ri < nrdy) {
            memmove(rdy + ri, rdy + ri + 1, (size_t)(nrdy - ri - 1) * sizeof(int));
            nrdy--;
        }
        pr += bd;
        pp += bdp;
        if (pr > mxr)
            mxr = pr;
        if (pp > mxp)
            mxp = pp;
        for (x = 0; x < ru[a + best].n; x++) {
            int u = ru[a + best].u[x], q_;
            while (ust[u] < ucnt[u] && done[acc[ust[u]] >> 2])
                ust[u]++;
            for (q_ = acs[u]; q_ < ucnt[u]; q_++)
                dcv[acc[q_] >> 2] = 0;
        }
        if (est[best] > clk)
            clk = est[best];
        for (x = head[best]; x >= 0; x = e[x].nx) {
            if (!--npred[e[x].to] && !done[e[x].to]) {
                int ti = e[x].to, ri2 = nrdy;
                while (ri2 > 0 && rdy[ri2 - 1] > ti)
                    ri2--;
                memmove(rdy + ri2 + 1, rdy + ri2, (size_t)(nrdy - ri2) * sizeof(int));
                rdy[ri2] = ti;
                nrdy++;
            }
            if (clk + e[x].lat > est[e[x].to])
                est[e[x].to] = clk + e[x].lat;
        }
        clk++;
        out[a + t] = o->i[a + best];
        if (lstrace && n > 1000)
            fprintf(stderr, "lstrace %d: [%d] pr %d pp %d %s%s clk %d est %d: %s\n", t, best, pr, pp, bcone ? "cone" : crit ? "crit" : "hgt", bnow ? "" : " wait", clk, est[best], o->i[a + best].text);
    }
    if (getenv("PX_LSLOG"))
        fprintf(stderr, "lsched: stretch %d (%d): %d cycles, %d edges, limit %d, %d registers alive at the end, most %d, predicates most %d; at the limit %d, of predicates %d\n", a, n, clk, ne, rlim, pr, mxr, mxp, ncr, ncp);
#undef LS_EDGE
#undef LS_ALIVE
    free(e), free(head), free(lastw), free(rd), free(rdh), free(mem), free(acs), free(acc), free(done), free(isp), free(pst), free(pfr);
    free(rdy);
    free(a0v), free(a0s), free(dcv), free(dcr);
    cl_ls_pover = mxp > plimp;
    return mxr;
}

static int cmp_int_asc(const void *x, const void *y)
{
    int p = *(const int *)x, q = *(const int *)y;
    return p < q ? -1 : p > q;
}

static void cl_reorder(struct px_mfunc *o, const struct cl *c)
{
    int cl_latg = getenv("PX_LATG") ? atoi(getenv("PX_LATG")) : 20;
    int ni = o->ni, a, b, i, j, k;
    struct px_minsn *out;
    struct cl_ru *ru;
    int *est;
    unsigned char *kind, *done;
    /* (PX_SCHEDV=3: by the scheduler's own distances, ss_gap_insn - the clock counts cycles, an instruction
       whose producers are far enough back goes first if the longest way from it to the stretch's end is
       the longest; else as before, by places) */
    int mode = px_isel_schedv(o->f) == 4 && px_isel_nols ? 3 : px_isel_schedv(o->f);
    int nwin[41];
    struct sass_insn *si = 0;
    struct ss_gi *gi = 0; /* (what ss_gap_pair wants of each instruction of si) */
    unsigned char *sok = 0;
    int *hgt = 0, *eto = 0, *ew = 0, *e0 = 0, ne = 0, cape = 0, *wby = 0, wst = 0;
    /* (a load from global memory, and what makes its address, may be placed from further ahead - PX_LDHOISTW, 64 -
       and before loads and stores of shared memory: the staging loops of nwc's weight gradient conv loaded two
       values, converted and stored them, loaded the next two ..., each pair waiting for memory alone, where ptxas
       has all eight loads out first. PX_NOLDHOIST: as before) */
    int ldhoist = !getenv("PX_NOLDHOIST") && !px_isel_noldhoist, farw = getenv("PX_LDHOISTW") ? atoi(getenv("PX_LDHOISTW")) : 64;
    /* (PX_LDHOISTS=1: loads from shared memory (LDS, LDSM) too, and what makes their addresses. nwc's mxf4 convs had
       their scale LDS 3 instructions ahead of the products that read them and their LDSMs 4.6, ptxas 45 and 15.5:
       mega2's 64x32 dconv q1a0f3fb74cf3ead3. Off by default until timed) */
    int ldhs = getenv("PX_LDHOISTS") && atoi(getenv("PX_LDHOISTS"));
    /* (PX_LDOPEN=n: global loads may come from as far as PX_LDHOISTW while fewer than n are out and unread) */
    int ldcap = getenv("PX_LDOPEN") ? atoi(getenv("PX_LDOPEN")) : 0, ldo[64], nldo = 0;
    /* (the longest straight line ordered as one: PX_STRETCHMAX, 600) */
    int smax = getenv("PX_STRETCHMAX") ? atoi(getenv("PX_STRETCHMAX")) : mode == 4 ? 4000 : 600;
    unsigned *lin = 0;
    int lnb = 0;
    int *lblk = 0;
    unsigned char *liveo = 0;
    int *fdef = 0;
    unsigned char *inlp = 0; /* (mode 4: the instruction is within a loop - from a label to a branch back to it) */
    unsigned char *far_ = 0, *msp = 0;
    int *cdnp = 0, *cdsh = 0, *cdsl = 0;
    int *rdh = 0, *rdp = 0, *rdj = 0, caprd = 0, nofarld = getenv("PX_NOFARLD") != 0, lmc = 0, lmok = 0;
    /* (PX_LDREGS=n: a load from global memory, and what makes its address, goes ahead of its turn only while the
       registers alive stay within n - or within the most the stretch needs in the order it came, if more. 128 by
       default; 0: any number, as before. nwc's fp4 weight gradient kernels went from 72 to 110 registers and got
       35% faster, the kernels that had 128 and more to 252 and spilled, twice as slow) */
    int ldregs = getenv("PX_LDREGS") ? atoi(getenv("PX_LDREGS")) : 128, pcur = 0, pcap = 0, ppk = 0, phc = 0;
    int *prem = 0;
    unsigned char *plive = 0, *pout = 0, *pisreg = 0, *phu = 0;
    unsigned *plv = 0;
    unsigned char *pli = 0;
    int *pcnt = 0;
    if (getenv("PX_NOSCHEDV") || mode <= 0 || ni < 3)
        return;
    memset(nwin, 0, sizeof nwin);
    if (mode == 3 && ldregs > 0 && farw > 64 && !getenv("PX_NOLDHOIST") && !px_isel_noldhoist) {
        int v, x;
        lin = cl_ulive(o, c, &lblk, &lnb);
        prem = (int *)calloc((size_t)c->nu + 1, sizeof(int));
        plive = (unsigned char *)calloc((size_t)4 * c->nu + 4, 1);
        pout = plive + c->nu + 1;
        pisreg = pout + c->nu + 1;
        phu = pisreg + c->nu + 1;
        plv = (unsigned *)malloc(((size_t)(c->nu + 31) / 32 + 1) * sizeof(unsigned));
        for (v = 0; v < o->nv; v++)
            if (o->vkind[v] != PX_R_PRED)
                for (x = 0; x < cl_width(o->vkind[v]); x++)
                    if (c->ub[v] + x < c->nu)
                        pisreg[c->ub[v] + x] = 1;
    }
    if (mode == 4) {
        lin = cl_ulive(o, c, &lblk, &lnb);
        liveo = (unsigned char *)malloc((size_t)2 * c->nu + 2);
        fdef = (int *)malloc(((size_t)c->nu + 1) * sizeof(int));
        for (k = 0; k < c->nu; k++)
            fdef[k] = ni;
        for (i = ni - 1; i >= 0; i--)
            for (k = 0; k < o->i[i].nop; k++)
                if (o->i[i].op[k].def) {
                    int v = o->i[i].op[k].v, x;
                    for (x = 0; x < cl_width(o->vkind[v]); x++)
                        fdef[c->ub[v] + x] = i;
                }
        inlp = (unsigned char *)calloc((size_t)ni + 1, 1);
        for (j = 0; j < ni; j++)
            if (o->i[j].target >= 0)
                for (i = j; i >= 0; i--)
                    if (o->i[i].label == o->i[j].target) {
                        memset(inlp + i, 1, (size_t)(j - i + 1));
                        break;
                    }
    }
    if (mode >= 3) {
        int nv = o->nv, *fake = (int *)malloc((size_t)(nv + 1) * sizeof(int)), *keep = o->phys;
        char line[PX_MTEXT + 80];
        const char *er;
        si = (struct sass_insn *)calloc((size_t)ni + 1, sizeof *si);
        sok = (unsigned char *)calloc((size_t)ni + 1, 1);
        hgt = (int *)calloc((size_t)(2 * ni + 2), sizeof(int));
        e0 = hgt + ni + 1;
        for (i = 0; i < nv; i++)
            fake[i] = o->vkind[i] == PX_R_PRED ? i % 6 : 8 + 4 * (i % 58);
        o->phys = fake;
        for (i = 0; i < ni; i++)
            if (o->i[i].text[0] && o->i[i].target < 0 && !strchr(o->i[i].text, '%')) {
                px_mprint_phys(o, &o->i[i], line);
                sok[i] = (unsigned char)(px_asm(line, 0, &si[i], &er) != 0);
            }
        gi = (struct ss_gi *)calloc((size_t)ni + 1, sizeof *gi);
        for (i = 0; i < ni; i++)
            if (sok[i] & 1)
                ss_gap_prep(&si[i], &gi[i]);
        for (i = 0; i < ni; i++) {
            int q_;
            for (q_ = 0; q_ < o->i[i].nop; q_++)
                if (o->i[i].op[q_].def && o->vkind[o->i[i].op[q_].v] == PX_R_PRED)
                    sok[i] |= 4;
        }
        o->phys = keep;
        free(fake);
    }
    out = (struct px_minsn *)malloc((size_t)ni * sizeof *out);
    ru = (struct cl_ru *)calloc((size_t)ni + 1, sizeof *ru);
    est = (int *)malloc((size_t)(ni + 1) * sizeof(int));
    kind = (unsigned char *)malloc((size_t)(4 * ni + 4));
    done = kind + ni + 1;
    far_ = done + ni + 1;
    msp = far_ + ni + 1;
    for (i = 0; i < ni; i++) {
        const struct px_minsn *mi = &o->i[i];
        int pl;
        kind[i] = (unsigned char)cl_rokind(mi);
        msp[i] = (unsigned char)(kind[i] == 2 ? cl_mspace(mi->text) : 0);
        far_[i] = 0;
        pl = kind[i] == 1;
        for (k = 0; k < mi->nop && kind[i]; k++) {
            int u0, n, use, def, u;
            cl_op(c, mi, pl, k, &u0, &n, &use, &def);
            /* (a register of several: all of it, so that the writes of its parts keep their order - the
               first one begins the value for the allocator) */
            if (cl_width(o->vkind[mi->op[k].v]) > 1) {
                u0 = c->ub[mi->op[k].v];
                n = cl_width(o->vkind[mi->op[k].v]);
            }
            for (u = u0; u < u0 + n; u++) {
                if (ru[i].n == 40) {
                    kind[i] = 0;
                    break;
                }
                ru[i].u[ru[i].n] = u;
                ru[i].d[ru[i].n] = (unsigned char)(use ? 1 : def == 2 ? 2 : 3);
                ru[i].n++;
            }
        }
        if (kind[i] && mi->guard >= 0) {
            if (ru[i].n == 40)
                kind[i] = 0;
            else {
                ru[i].u[ru[i].n] = c->ub[mi->guard];
                ru[i].d[ru[i].n++] = 1;
            }
        }
    }
    if (prem) {
        /* (what is alive at the ends of each stretch, for the units it names: in one pass backwards) */
        int uw = (c->nu + 31) / 32 + 1, cnt = 0, *sa = (int *)malloc(((size_t)ni + 1) * 2 * sizeof(int)), *sb = sa + ni + 1, u, x;
        for (a = 0; a < ni; a = b) {
            if (!kind[a])
                b = a + 1;
            else
                for (b = a; b < ni && kind[b] && b - a < smax; b++)
                    ;
            for (i = a; i < b; i++)
                sa[i] = a, sb[i] = b;
        }
        pli = (unsigned char *)calloc((size_t)ni * 80 + 1, 1);
        pcnt = (int *)calloc((size_t)ni + 1, sizeof(int));
        for (i = ni - 1; i >= 0; i--) {
            const struct px_minsn *mi = &o->i[i];
            int pl = cl_rokind(mi) == 1, u0, nn, use, def, j;
            if (i == ni - 1 || lblk[i] != lblk[i + 1]) {
                memcpy(plv, lin + ((size_t)lnb + (size_t)lblk[i]) * (size_t)uw, (size_t)uw * sizeof(unsigned));
                cnt = 0;
                for (u = 0; u < c->nu; u++)
                    if (pisreg[u] && (plv[u >> 5] >> (u & 31) & 1))
                        cnt++;
            }
            if (kind[i] && i == sb[i] - 1)
                for (j = sa[i]; j <= i; j++)
                    for (x = 0; x < ru[j].n; x++)
                        u = ru[j].u[x], pli[(size_t)j * 80 + 40 + x] = (unsigned char)(plv[u >> 5] >> (u & 31) & 1);
#define PL_SET(u_, on_) do { unsigned m_ = 1u << ((u_) & 31), o_ = plv[(u_) >> 5] & m_; if ((on_) && !o_) plv[(u_) >> 5] |= m_, cnt += pisreg[u_]; \
        else if (!(on_) && o_) plv[(u_) >> 5] &= ~m_, cnt -= pisreg[u_]; } while (0)
            for (k = 0; k < mi->nop; k++) {
                cl_op(c, mi, pl, k, &u0, &nn, &use, &def);
                if (def)
                    for (u = u0; u < u0 + nn; u++)
                        PL_SET(u, 0);
            }
            if (mi->guard >= 0)
                PL_SET(c->ub[mi->guard], 1);
            for (k = 0; k < mi->nop; k++) {
                cl_op(c, mi, pl, k, &u0, &nn, &use, &def);
                if (use)
                    for (u = u0; u < u0 + nn; u++)
                        PL_SET(u, 1);
            }
#undef PL_SET
            if (kind[i] && i == sa[i]) {
                for (j = i; j < sb[i]; j++)
                    for (x = 0; x < ru[j].n; x++)
                        u = ru[j].u[x], pli[(size_t)j * 80 + x] = (unsigned char)(plv[u >> 5] >> (u & 31) & 1);
                pcnt[i] = cnt;
            }
        }
        free(sa);
    }
    for (a = 0; a < ni; a = b) {
        int n, t, lo;
        if (!kind[a]) {
            out[a] = o->i[a];
            b = a + 1;
            continue;
        }
        for (b = a; b < ni && kind[b] && b - a < smax; b++)
            ;
        n = b - a;
        if (getenv("PX_STRETCHLOG"))
            fprintf(stderr, "stretch %d..%d (%d), ends with: %s\n", a, b, n, b < ni ? o->i[b].text : "-");
        /* (PX_SCHEDVR=a-b: only the stretches that begin with a statement on lines a to b) */
        if (getenv("PX_SCHEDVR") && strchr(getenv("PX_SCHEDVR"), '-')) {
            int st_ = o->i[a].stmt;
            long ln = st_ >= 0 && st_ < o->f->nst ? o->f->st[st_].line : -1;
            if (ln < atol(getenv("PX_SCHEDVR")) || ln > atol(strchr(getenv("PX_SCHEDVR"), '-') + 1)) {
                for (i = a; i < b; i++)
                    out[i] = o->i[i];
                continue;
            }
        }
        for (i = a; i < b; i++) {
            done[i] = 0;
            est[i] = 0;
        }
        lo = a;
        if (mode == 4 && n > 1) {
            /* (what is alive after the stretch: from the block's end backwards) */
            int e2 = b, rlim, uw = (c->nu + 31) / 32 + 1, u, lsover = getenv("PX_LS_OVER") ? atoi(getenv("PX_LS_OVER")) : px_isel_ffma(o->f) ? 0 : 1 << 20, lr,
                lsm = getenv("PX_LS_SELM") ? atoi(getenv("PX_LS_SELM")) : 32, lm;
            unsigned *lv = (unsigned *)malloc((size_t)uw * sizeof(unsigned));
            while (e2 < ni && lblk[e2] == lblk[a])
                e2++;
            memcpy(lv, lin + ((size_t)lnb + (size_t)lblk[a]) * (size_t)uw, (size_t)uw * sizeof(unsigned));
            for (i = e2 - 1; i >= b; i--) {
                const struct px_minsn *mi = &o->i[i];
                int pl = cl_rokind(mi) == 1, u0, nn, use, def;
                for (k = 0; k < mi->nop; k++) {
                    cl_op(c, mi, pl, k, &u0, &nn, &use, &def);
                    if (def)
                        for (u = u0; u < u0 + nn; u++)
                            lv[u >> 5] &= ~(1u << (u & 31));
                }
                if (mi->guard >= 0)
                    lv[c->ub[mi->guard] >> 5] |= 1u << (c->ub[mi->guard] & 31);
                for (k = 0; k < mi->nop; k++) {
                    cl_op(c, mi, pl, k, &u0, &nn, &use, &def);
                    if (use)
                        for (u = u0; u < u0 + nn; u++)
                            lv[u >> 5] |= 1u << (u & 31);
                }
            }
            for (u = 0; u < c->nu; u++)
                liveo[u] = (unsigned char)(lv[u >> 5] >> (u & 31) & 1);
            free(lv);
            /* (an fp8 kernel held by .minnctapersm has no margin: the mxf8q 48x48 conv, .minnctapersm 2, 128 registers as
               ptxas has it, gave up the list order at 110 - loads 4 instructions ahead of their products for ptxas's 14) */
            /* (nor one in a loop: the products' tile loads of a conv's main loop then stand further ahead of their
               uses - nwc winding's bf16 dconv 48x48, .minnctapersm 2, 124 registers and its staging FADDs 46
               instructions after their LDGs, 25.2 ms; with none 126, a few spills more, 61 after, 24.3 ms, as ptxas
               trades spills for distance. Not in straight code: the unrolled 32x32 dconvs went from 126 to 80
               registers and spilled 3-8% slower. PX_LS_LOOPM=n: the margin in loops, -1: as elsewhere) */
            /* (once for the function: it looks over every statement, and was asked for each stretch - 1% of own SASS's time) */
            if (!lmok)
                lmc = ls_margin(o->f), lmok = 1;
            lm = lmc;
            if (inlp[a] && px_isel_loopm0 && !getenv("PX_LS_MARGIN") && (!getenv("PX_LS_LOOPM") || atoi(getenv("PX_LS_LOOPM")) >= 0))
                lm = getenv("PX_LS_LOOPM") ? atoi(getenv("PX_LS_LOOPM")) : 0;
            rlim = px_ra_limit(o->f) - lm;
            if (px_isel_lsrmax > 0 && rlim > px_isel_lsrmax - lm)
                rlim = px_isel_lsrmax - lm;
            if (px_isel_noldhoist)
                rlim -= rlim / 4;
            rlim -= px_isel_lscut;
            for (k = 0; k < c->nu; k++)
                liveo[c->nu + 1 + k] = (unsigned char)(fdef[k] < a);
            /* (nor one that keeps more predicates alive than its limit: they cannot go to the frame, and one such stretch
               made the allocation of the whole order fail - nwcs bf16 dconv 64x48, a bounds checks 96 instructions
               with 8 predicates alive at once, its 159 tile loads then each issued 2 matrix products before its use,
               ptxas 32. PX_LS_POVER=1: kept) */
            /* (nor one it keeps more alive in than the order selected does, by more than PX_LS_SELM=n (32; -1: any):
               at its limit the list order places what opens least first, and where the stretch began at the limit -
               nwc's bf16 dconv 56x56, 105 of 110 alive from before it, 8 predicates its bounds checks wanted - it
               put the coordinates of every staging load out ahead of the checks that read them: 390 alive where the
               order selected has 122, 307 loads from the frame each pass of the loop, 2.1 times ptxas' time) */
            if ((((lr = cl_lsched(o, c, a, b, kind, msp, ru, gi, sok, liveo, liveo + c->nu + 1, rlim, out)) <= rlim + lsover || lsover < 0) &&
                 (lsm < 0 || lr <= rlim || lr <= cl_ls_sel + lsm)) &&
                (!cl_ls_pover || getenv("PX_LS_POVER"))) {
                px_isel_lsused = 1;
                continue;
            }
            /* (a stretch its order keeps more alive in than the limit - the matrix product of nwc's f32 weight
               gradient, 146 for 78 - goes in the order below, and the others keep the list order: else the whole
               function went to the order below, its staging loads each waited for alone. PX_LS_OVER=n: n over
               the limit are kept; -1: every stretch keeps the list order) */
        }
        if (mode >= 3) {
            /* the readers of each one's result within 80 places, with their distances; the longest way on */
            int clk = 0, nout = 0, outp[16], npo = 0, po[16], plim = getenv("PX_SCHEDVP") ? atoi(getenv("PX_SCHEDVP")) : 3;
            int blim = getenv("PX_SCHEDVB") ? atoi(getenv("PX_SCHEDVB")) : 3;
            /* (how far ahead of the first one not placed a candidate may stand: 3. More opens more values at
               once and the frame takes them: the fp4 wgrad kernel is 17% slower with 40, 2% faster with 3) */
            int win = cl_reach(o, a);
            ne = 0;
            if (blim > 15)
                blim = 15;
            if (!wby) {
                wby = (int *)malloc(((size_t)c->nu + 1) * sizeof(int));
                for (k = 0; k <= c->nu; k++)
                    wby[k] = -1;
            }
            /* (the readers of each unit after i, nearest first - rdh the first, a list in rdp - kept as i goes back: the
               readers of what i writes are those of its units, and not a look at each of the 80 after it, or at the
               whole stretch after a load: that search was 4% of own SASS's time) */
            if (!rdh) {
                rdh = (int *)malloc(((size_t)c->nu + 1) * sizeof(int));
                for (k = 0; k <= c->nu; k++)
                    rdh[k] = -1;
            }
            {
                int nrd = 0;
                for (i = a; i < b; i++)
                    nrd += ru[i].n;
                if (nrd + 1 > caprd) {
                    caprd = 2 * nrd + 1;
                    rdp = (int *)realloc(rdp, (size_t)caprd * 2 * sizeof(int));
                    rdj = (int *)realloc(rdj, (size_t)caprd * sizeof(int));
                }
                nrd = 0;
            for (i = b - 1; i >= a; i--) {
                int h = 1, nw = 0, odd = 0, jlim = kind[i] == 2 && !nofarld ? b : i + 81 < b ? i + 81 : b, ncj = 0, q = 0;
                e0[i] = ne;
                wst++;
                /* (what i writes marked in wby, so that a reader is found in one pass over j's units and not one for
                   each unit i writes: this search was a tenth of own SASS's time; a unit out of range - none is - looks
                   as before) */
                for (k = 0; k < ru[i].n; k++)
                    if (ru[i].d[k] & 2) {
                        nw++;
                        if (ru[i].u[k] >= 0 && ru[i].u[k] < c->nu)
                            wby[ru[i].u[k]] = wst;
                        else
                            odd = 1;
                    }
                if (nw && !odd) {
                    for (k = 0; k < ru[i].n; k++)
                        if (ru[i].d[k] & 2) {
                            int p_;
                            for (p_ = rdh[ru[i].u[k]]; p_ >= 0 && rdp[2 * p_] < jlim; p_ = rdp[2 * p_ + 1])
                                rdj[ncj++] = rdp[2 * p_];
                        }
                    if (ncj > 32)
                        qsort(rdj, (size_t)ncj, sizeof(int), cmp_int_asc);
                    if (ncj > 1) {
                        int x_, y_, z_;
                        for (x_ = 1; x_ < ncj; x_++) {
                            z_ = rdj[x_];
                            for (y_ = x_; y_ > 0 && rdj[y_ - 1] > z_; y_--)
                                rdj[y_] = rdj[y_ - 1];
                            rdj[y_] = z_;
                        }
                        for (x_ = 1, y_ = 1; x_ < ncj; x_++)
                            if (rdj[x_] != rdj[y_ - 1])
                                rdj[y_++] = rdj[x_];
                        ncj = y_;
                    }
                }
                for (j = i + 1; nw && (odd ? j < jlim : q < ncj); j++) {
                    int x, y, hit = 0, w = 5, kd = 0;
                    if (!odd) {
                        j = rdj[q++];
                        hit = 1;
                    } else
                        for (x = 0; x < ru[i].n && !hit; x++)
                            if (ru[i].d[x] & 2)
                                for (y = 0; y < ru[j].n; y++)
                                    if (ru[j].u[y] == ru[i].u[x] && (ru[j].d[y] & 1)) {
                                        hit = 1;
                                        break;
                                    }
                    if (!hit)
                        continue;
                    if ((sok[i] & 1) && (sok[j] & 1)) {
                        w = ss_gap_pair(&gi[i], &gi[j], &kd);
                        if (w < 1)
                            w = 1;
                        if (getenv("PX_GAPLOG") && j - i <= 3)
                            fprintf(stderr, "gap %d k%d | %s | %s\n", w, kd, o->i[i].text, o->i[j].text);
                    } else if (kind[i] == 2)
                        w = 20;
                    if (ne == cape) {
                        cape = cape ? 2 * cape : 4096;
                        eto = (int *)realloc(eto, (size_t)cape * sizeof(int));
                        ew = (int *)realloc(ew, (size_t)cape * sizeof(int));
                    }
                    if (kd == SS_K_BARRIER)
                        sok[i] |= 2; /* (its result comes behind a barrier) */
                    /* (a load from global memory takes hundreds of cycles, not the scheduler's 20: what waits for
                       it goes as far after it as the stretch allows - the sums of four loads in an unrolled loop
                       went in between the fourth load and what made its address. PX_LATG=n: n) */
                    if (kd == SS_K_BARRIER && u4_load(o->i[i].text) && w < cl_latg)
                        w = cl_latg;
                    eto[ne] = j;
                    ew[ne++] = w;
                    if (w + hgt[j] > h)
                        h = w + hgt[j];
                    if (far_[j] && kind[i] != 2)
                        far_[i] = 1;
                }
                hgt[i] = h;
                if (ldhoist && (msp[i] == 3 || (msp[i] == 1 && ldhs)))
                    far_[i] = 1;
                for (k = 0; k < ru[i].n; k++)
                    if ((ru[i].d[k] & 1) && ru[i].u[k] >= 0 && ru[i].u[k] < c->nu) {
                        rdp[2 * nrd] = i;
                        rdp[2 * nrd + 1] = rdh[ru[i].u[k]];
                        rdh[ru[i].u[k]] = nrd++;
                    }
            }
                for (i = a; i < b; i++)
                    for (k = 0; k < ru[i].n; k++)
                        if (ru[i].u[k] >= 0 && ru[i].u[k] < c->nu)
                            rdh[ru[i].u[k]] = -1;
            }
            /* (e0[i] .. e0[i - 1] or ne for the first: the edges were made from the back) */
            /* (PX_SCHEDVTRY: the order is made for several reaches ahead - none, 3, 8, 20, 40 - and the one
               kept whose last instruction issues first by these distances, a longer reach only when that
               is a tenth sooner again. Not by default: in the fp4 wgrad kernel it takes 1 ms off the block
               that unpacks 18 values and puts 4 to 20 onto each of the others - 124 ms for 109 -, for
               what a longer reach keeps alive at once. PX_SCHEDVMAX: no reach beyond; PX_SCHEDVLOG.
               PX_SCHEDVP: how many predicates may be written and unread, 3) */
            {
            static const int wl[5] = {0, 3, 8, 20, 40};
            int tr, bestc = -1, bestw = -1, ntr = getenv("PX_SCHEDVW") || !getenv("PX_SCHEDVTRY") ? 1 : px_isel_safe ? 2 : 5;
            for (tr = 0; tr <= ntr; tr++) {
            /* (one reach only: the order is made once, not once to weigh it and once more to keep it) */
            int last = tr == ntr || ntr == 1;
            if (ntr == 1)
                bestw = win;
            else if (last) {
                if (bestw < 0)
                    break;
                win = bestw;
            } else if (ntr != 1) {
                win = wl[tr];
                if (getenv("PX_SCHEDVMAX") && win > atoi(getenv("PX_SCHEDVMAX")))
                    continue;
            }
            for (i = a; i < b; i++) {
                done[i] = 0;
                est[i] = 0;
            }
            lo = a;
            clk = 0;
            nout = 0;
            npo = 0;
            nldo = 0;
            if (cdnp)
                free(cdnp), free(cdsh), free(cdsl), cdnp = 0;
            if (!getenv("PX_NOCLASHDAG"))
                cl_clashdag(ru, a, b, &cdnp, &cdsh, &cdsl);
            if (prem) {
                /* (what is alive before the stretch and after it; the most alive in the order as it came) */
                int u, x, pk, rep;
                for (rep = 0; rep < 2; rep++) {
                    pcur = pcnt[a];
                    for (i = a; i < b; i++)
                        for (x = 0; x < ru[i].n; x++) {
                            u = ru[i].u[x];
                            plive[u] = pli[(size_t)i * 80 + x];
                            pout[u] = pli[(size_t)i * 80 + 40 + x];
                            prem[u] = 0;
                            phu[u] = 0;
                        }
                    for (i = a; i < b; i++)
                        for (x = 0; x < ru[i].n; x++)
                            if (ru[i].d[x] & 1)
                                prem[ru[i].u[x]]++;
                    if (rep)
                        break;
                    pk = pcur;
                    for (i = a; i < b; i++) {
                        cl_pstep(&ru[i], prem, plive, pout, pisreg, &pcur, 0, 0, 0);
                        if (pcur > pk)
                            pk = pcur;
                    }
                    pcap = px_ra_limit(o->f) - 16 < ldregs ? px_ra_limit(o->f) - 16 : ldregs;
                    ppk = pk;
                    phc = 0;
                }
                if (getenv("PX_LDREGLOG") && n > 30)
                    fprintf(stderr, "ldregs: stretch %d (%d): alive before %d, most %d, cap %d\n", a, n, pcur, ppk, pcap);
            }
            for (t = 0; t < n; t++) {
                int best = -1, mem1 = -1, e1;
                while (lo < b && done[lo])
                    lo++;
                for (i = lo; i < b; i++)
                    if (!done[i] && kind[i] == 2) {
                        mem1 = i;
                        break;
                    }
                /* (the predicates written and still to be read: with plim of them, nothing that writes
                   another goes before its turn - there are seven, and others are alive across the stretch) */
                for (j = 0; j < npo;) {
                    int pp = po[j], q1 = pp > a ? e0[pp - 1] : ne, open = 0;
                    for (k = e0[pp]; k < q1; k++)
                        if (!done[eto[k]])
                            open = 1;
                    if (open)
                        j++;
                    else
                        po[j] = po[--npo];
                }
                for (i = lo; i < b && (i - lo <= win || (ldhoist && i - lo <= farw)); i++) {
                    int ok = 1, ri, rb;
                    if (done[i] || (i - lo > win && !far_[i]))
                        continue;
                    if (ldcap && i - lo > win && nldo >= ldcap)
                        continue;
                    if (prem && i - lo > 64 && i - lo > win && ppk + phc + cl_pinc(&ru[i], plive, pisreg) > pcap)
                        continue;
                    if (kind[i] == 2 && i != mem1) {
                        if (!ldhoist || !msp[i])
                            continue;
                        for (j = mem1; j < i && ok; j++)
                            if (!done[j] && kind[j] == 2 && !cl_mswap(msp[j], msp[i]))
                                ok = 0;
                        if (!ok)
                            continue;
                    }
                    if (i != lo && npo >= plim && (sok[i] & 4))
                        continue;
                    if (cdnp)
                        ok = !cdnp[i - a];
                    else
                        for (j = lo; j < i && ok; j++)
                            if (!done[j] && cl_clash(&ru[j], &ru[i]))
                                ok = 0;
                    if (!ok)
                        continue;
                    if (best < 0) {
                        best = i;
                        continue;
                    }
                    /* (the scoreboard has six barriers: with blim results behind one and unread, another
                       such producer goes last) */
                    if (nout >= blim && ((sok[i] & 2) != 0) != ((sok[best] & 2) != 0) && !(ldhoist && (msp[i] == 3 || msp[best] == 3))) {
                        if (!(sok[i] & 2))
                            best = i;
                        continue;
                    }
                    ri = est[i] <= clk, rb = est[best] <= clk;
                    if (ri != rb ? ri : ri ? hgt[i] > hgt[best] : est[i] < est[best] || (est[i] == est[best] && hgt[i] > hgt[best]))
                        best = i;
                }
                if (best < 0)
                    best = lo;
                done[best] = 1;
                if (cdnp)
                    for (k = cdsh[best - a]; k < cdsh[best - a + 1]; k++)
                        cdnp[cdsl[k] - a]--;
                if (prem)
                    cl_pstep(&ru[best], prem, plive, pout, pisreg, &pcur, phu, best - lo > 64, &phc);
                if (last)
                    out[a + t] = o->i[best];
                if (est[best] > clk)
                    clk = est[best];
                e1 = best + 1 < b ? e0[best + 1] : 0;
                /* (edges of best: from e0[best] up to where the one before it in the making - best + 1 - began;
                   made from the back, so best's lie after best + 1's: e0[best + 1] .. ? no: best's begin at
                   e0[best] and end where best - 1's begin) */
                e1 = best > a ? e0[best - 1] : ne;
                for (k = e0[best]; k < e1; k++)
                    if (!done[eto[k]] && clk + ew[k] > est[eto[k]])
                        est[eto[k]] = clk + ew[k];
                /* (best reads what was behind a barrier: that barrier is free again) */
                for (j = 0; j < nout;) {
                    int pp = outp[j], q1 = pp > a ? e0[pp - 1] : ne, hit = 0;
                    for (k = e0[pp]; k < q1; k++)
                        if (eto[k] == best)
                            hit = 1;
                    if (hit)
                        outp[j] = outp[--nout];
                    else
                        j++;
                }
                if ((sok[best] & 2) && e1 > e0[best] && nout < 16)
                    outp[nout++] = best;
                if (ldcap) {
                    /* (the loads out: best may read one) */
                    for (j = 0; j < nldo;) {
                        int pp = ldo[j], q1 = pp > a ? e0[pp - 1] : ne, open = 0;
                        for (k = e0[pp]; k < q1; k++)
                            if (!done[eto[k]])
                                open = 1;
                        if (open && !(eto[e0[pp]] == best && 0))
                            j++;
                        else
                            ldo[j] = ldo[--nldo];
                    }
                    if (msp[best] == 3 && e1 > e0[best] && nldo < 64)
                        ldo[nldo++] = best;
                    if (getenv("PX_LDOPENLOG") && msp[best] == 3)
                        fprintf(stderr, "ldopen: stretch %d: load %d placed %d (lo %d), %d out\n", a, best, t, lo, nldo);
                }
                if ((sok[best] & 4) && e1 > e0[best] && npo < 16)
                    po[npo++] = best;
                clk++;
            }
            if (!last && (bestc < 0 || (win <= 3 ? clk < bestc : 10 * clk <= 9 * bestc))) {
                bestc = clk;
                bestw = win;
            }
            if (!last && getenv("PX_SCHEDVLOG") && n > 30)
                fprintf(stderr, "reorder: stretch at %d of %d: reach %d: %d cycles\n", a, n, win, clk);
            if (ntr == 1)
                break;
            }
            if (bestw >= 0 && bestw < 41)
                nwin[bestw]++;
            }
            continue;
        }
        /* (cl_clash against each one before it not placed, as the clash graph's count of predecessors not placed: the
           pairwise test was 4% of own SASS's time. Only where every unit is one the graph takes - all are) */
        if (cdnp)
            free(cdnp), free(cdsh), free(cdsl), cdnp = 0;
        if (!getenv("PX_NOCLASHDAG")) {
            int odd = 0, x;
            for (i = a; i < b && !odd; i++)
                for (x = 0; x < ru[i].n; x++)
                    if (ru[i].u[x] < 0)
                        odd = 1;
            if (!odd)
                cl_clashdag(ru, a, b, &cdnp, &cdsh, &cdsl);
        }
        for (t = 0; t < n; t++) {
            int best = -1, mem1 = -1;
            while (lo < b && done[lo])
                lo++;
            for (i = lo; i < b; i++)
                if (!done[i] && kind[i] == 2) {
                    mem1 = i;
                    break;
                }
            for (i = lo; i < b && i - lo <= 40; i++) {
                int ok = 1;
                if (done[i] || (kind[i] == 2 && i != mem1))
                    continue;
                if (cdnp)
                    ok = !cdnp[i - a];
                else
                    for (j = lo; j < i && ok; j++)
                        if (!done[j] && cl_clash(&ru[j], &ru[i]))
                            ok = 0;
                if (!ok)
                    continue;
                if (best < 0 || (est[i] > t ? est[i] : t) < (est[best] > t ? est[best] : t))
                    best = i;
            }
            if (best < 0)
                best = lo;
            done[best] = 1;
            if (cdnp)
                for (k = cdsh[best - a]; k < cdsh[best - a + 1]; k++)
                    cdnp[cdsl[k] - a]--;
            out[a + t] = o->i[best];
            /* (what reads its result should come 5 places later, 8 after a load) */
            for (i = lo; i < b && i - lo <= 80; i++)
                if (!done[i]) {
                    int x, y, hit = 0;
                    for (x = 0; x < ru[best].n && !hit; x++)
                        if (ru[best].d[x] & 2)
                            for (y = 0; y < ru[i].n; y++)
                                if (ru[i].u[y] == ru[best].u[x] && (ru[i].d[y] & 1)) {
                                    hit = 1;
                                    break;
                                }
                    if (hit && t + (kind[best] == 2 ? 8 : 5) > est[i])
                        est[i] = t + (kind[best] == 2 ? 8 : 5);
                }
        }
    }
    memcpy(o->i, out, (size_t)ni * sizeof *out);
    free(out);
    free(ru);
    free(wby);
    free(est);
    free(kind);
    if (mode >= 3 && getenv("PX_SCHEDVLOG"))
        fprintf(stderr, "reorder: stretches left as selected %d, with reach 3: %d, 8: %d, 20: %d, 40: %d\n", nwin[0], nwin[3], nwin[8], nwin[20], nwin[40]);
    free(lin);
    free(cdnp), free(cdsh), free(cdsl);
    free(rdh), free(rdp), free(rdj);
    free(prem), free(plive), free(plv), free(pli), free(pcnt);
    free(lblk);
    free(liveo);
    free(fdef);
    free(inlp);
    free(si);
    free(gi);
    free(sok);
    free(hgt);
    free(eto);
    free(ew);
}

/* Whether px_asm takes mi as it stands, with made-up machine registers (a form a fold would make) */
static int asm_ok(struct px_mfunc *o, const struct px_minsn *mi)
{
    static int *fake;
    static int nfake;
    int *keep = o->phys, x, np = 0, nr = 0, ok;
    char line[PX_MTEXT + 80];
    const char *er;
    struct sass_insn si;
    if (nfake < o->nv + 1) {
        free(fake);
        nfake = o->nv + 1;
        fake = (int *)malloc((size_t)nfake * sizeof(int));
        for (x = 0; x < nfake; x++)
            fake[x] = -1;
    }
    for (x = 0; x < mi->nop; x++)
        if (fake[mi->op[x].v] < 0)
            fake[mi->op[x].v] = o->vkind[mi->op[x].v] == PX_R_PRED ? np++ : 8 + 8 * nr++;
    if (mi->guard >= 0 && fake[mi->guard] < 0)
        fake[mi->guard] = np++;
    ok = np <= 6;
    if (ok) {
        o->phys = fake;
        px_mprint_phys(o, mi, line);
        o->phys = keep;
        ok = px_asm(line, 0, &si, &er) != 0 && si.cls >= 0;
    }
    for (x = 0; x < mi->nop; x++)
        fake[mi->op[x].v] = -1;
    if (mi->guard >= 0)
        fake[mi->guard] = -1;
    return ok;
}

/* Two instructions as one, where the first's result is read by the second alone, in its block, with what the
   first read not written between (PX_NOFOLD: none):
     SHF.L.U32 a, x, k, RZ; IADD r, a, b   ->  LEA r, x, b, k         (r = (x << k) + b)
     IADD a, x, c1;         IADD r, a, c2  ->  IADD r, x, c1 + c2
   The first is then read by nobody and goes with what nobody reads.
   And a mask of a mask is one mask of what the first masked, whoever else reads the first (PRMT x, 0x7710 is
   the mask 0xffff): a = x & m1; r = a & m2 -> r = x & (m1 & m2) - the same masks of the same register are
   then one, by what follows. */
static void cl_fold(struct px_mfunc *o)
{
    int ni = o->ni, nv = o->nv, i, j, k, blkid = 1, nf = 0, nmk = 0, nma = 0, nmae = 0;
    int *nuse, *ndef, *defat, *stamp, *mat, *mm;
    int npa = 0, nmu = 0, nofoldmu = getenv("PX_NOFOLDMU") != 0, nopand = getenv("PX_NOPAND") != 0, nofold0 = getenv("PX_NOFOLD0") != 0, nokb = getenv("PX_NOKB") != 0, nkb = 0;
    unsigned long *kb;
    int *kbs;
    if (getenv("PX_NOFOLD"))
        return;
    kb = (unsigned long *)calloc((size_t)nv + 1, sizeof *kb);
    kbs = (int *)calloc((size_t)nv + 1, sizeof(int));
    nuse = (int *)calloc((size_t)(nv + 1) * 6, sizeof(int));
    ndef = nuse + nv + 1, defat = ndef + nv + 1, stamp = defat + nv + 1;
    mat = stamp + nv + 1, mm = mat + nv + 1; /* (of a register written by a mask: that instruction + 1, the mask) */
    for (i = 0; i < ni; i++) {
        const struct px_minsn *mi = &o->i[i];
        if (mi->guard >= 0)
            nuse[mi->guard]++;
        for (k = 0; k < mi->nop; k++) {
            if (mi->op[k].def)
                ndef[mi->op[k].v]++;
            if (!mi->op[k].def || mi->op[k].def == 3)
                nuse[mi->op[k].v]++;
        }
    }
    for (i = 0; i < o->npack; i++) {
        nuse[o->pack[i].g] += 2;
        for (k = 0; k < o->pack[i].n; k++)
            nuse[o->pack[i].v[k]] += 2;
    }
    for (j = 0; j < ni; j++) {
        struct px_minsn *mi = &o->i[j];
        if (mi->label >= 0)
            blkid++;
        if (mi->guard < 0 && mi->nop == 3 && (!strcmp(mi->text, "IADD \1" "0, \1" "1, \1" "2") || !strcmp(mi->text, "IADD \1" "0, \1" "1, -\1" "2")) &&
                   mi->op[0].def == 1 && !mi->op[1].def && !mi->op[2].def && !mi->op[0].half && o->vkind[mi->op[0].v] == PX_R_B32 && !nofoldmu) {
            /* a product by a number (or a shift to the left) read by sums again: each sum is one IMAD of the factor, as
               ptxas has them, "IMAD t, x, c, RZ; IADD r, b, -t" -> "IMAD r, x, -c, b", whoever else reads t - when
               none is left, t goes (x * 10 was IMAD.SHL, IMAD.IADD, IMAD.IADD in nwc's index arithmetic, 381 IMAD in
               its C=16 conv for ptxas's 265). PX_NOFOLDMU */
            int neg = mi->text[strlen(mi->text) - 3] == '-', p;
            for (p = neg ? 2 : 1; p <= 2; p++) {
                int a = mi->op[p].v, x;
                long c = 0, lsh = 0;
                const struct px_minsn *d;
                if (mi->op[p].half || mi->op[3 - p].v == a || nuse[a] < 1 || ndef[a] != 1 || stamp[a] != blkid || o->vkind[a] != PX_R_B32)
                    continue;
                d = &o->i[defat[a]];
                if (d->guard >= 0 || d->nop != 2 || d->op[0].def != 1 || d->op[1].def || d->op[0].half || d->op[1].half || d->op[0].v != a ||
                    o->vkind[d->op[1].v] != PX_R_B32)
                    continue;
                if (!strncmp(d->text, "SHF.L.U32 \1" "0, \1" "1, ", 18) && (k = cl_imm(d->text + 18, &c)) != 0 && !strcmp(d->text + 18 + k, ", RZ") && c >= 1 && c <= 30) {
                    if (nuse[a] == 1 && !neg)
                        continue; /* (LEA, below) */
                    lsh = c;
                    c = 1L << c;
                }
                else if ((!strncmp(d->text, "IMAD \1" "0, \1" "1, ", 13) && (k = cl_imm(d->text + 13, &c)) != 0 && !strcmp(d->text + 13 + k, ", RZ")) ||
                         (!strncmp(d->text, "IMAD.SHL.U32 \1" "0, \1" "1, ", 21) && (k = cl_imm(d->text + 21, &c)) != 0 && !strcmp(d->text + 21 + k, ", RZ"))) {
                    c &= 0xffffffffL;
                    if (c >= 2 && c <= (1L << 30) && !(c & (c - 1)))
                        for (lsh = 0; (1L << lsh) < c; lsh++)
                            ;
                }
                else
                    continue;
                x = d->op[1].v;
                if (x == a || (stamp[x] == blkid && defat[x] > defat[a]))
                    continue;
                {
                    struct px_mop other = mi->op[3 - p];
                    unsigned long cc = (unsigned long)(neg ? (0 - (unsigned long)c) : (unsigned long)c) & 0xfffffffful;
                    mi->op[1] = d->op[1];
                    mi->op[2] = other;
                    /* (a shift: LEA, which the integer pipe does, where IMAD takes the FMA pipe from an attention
                       kernel's exponentials and products - nwc's attention forward, its int64 index arithmetic in 32
                       bits, had 12 "IMAD r, x, 0x2, y" in its loop. PX_NOLEAMU) */
                    if (lsh && !neg && !getenv("PX_NOLEAMU"))
                        sprintf(mi->text, "LEA \1" "0, \1" "1, \1" "2, 0x%lx", (unsigned long)lsh);
                    else
                        sprintf(mi->text, "IMAD \1" "0, \1" "1, 0x%lx, \1" "2", cc);
                    nuse[a]--;
                    nuse[x]++;
                    nf++;
                    nmu++;
                }
                break;
            }
        }
        if (mi->guard < 0 && mi->nop == 2 && !strncmp(mi->text, "IADD \1" "0, \1" "1, 0x", 15) && mi->op[0].def == 1 && !mi->op[1].def &&
            !mi->op[0].half && !mi->op[1].half && o->vkind[mi->op[0].v] == PX_R_B32 && !getenv("PX_NOLEAI")) {
            /* a shifted value plus a number: "SHF.L.U32 a, x, k, RZ; IADD r, a, c" -> "LEA r, x, c, k", as ptxas has
               the exponent of each fp4 value nwc's mxf4 epilogues decode (PX_NOLEAI) */
            int a = mi->op[1].v, x;
            long c = 0, sh = 0;
            const struct px_minsn *d;
            if (cl_imm(mi->text + 13, &c) && !mi->text[13 + cl_imm(mi->text + 13, &c)] && nuse[a] == 1 && ndef[a] == 1 && stamp[a] == blkid &&
                o->vkind[a] == PX_R_B32 && (d = &o->i[defat[a]])->guard < 0 && d->nop == 2 && d->op[0].def == 1 && !d->op[1].def && !d->op[1].half &&
                o->vkind[d->op[1].v] == PX_R_B32 && !strncmp(d->text, "SHF.L.U32 \1" "0, \1" "1, ", 18) && (k = cl_imm(d->text + 18, &sh)) != 0 &&
                !strcmp(d->text + 18 + k, ", RZ") && sh >= 1 && sh <= 31 && (x = d->op[1].v) != a && !(stamp[x] == blkid && defat[x] > defat[a])) {
                struct px_minsn t = *mi;
                t.op[1] = d->op[1];
                sprintf(t.text, "LEA \1" "0, \1" "1, 0x%lx, 0x%lx", (unsigned long)c & 0xfffffffful, (unsigned long)sh);
                if (asm_ok(o, &t)) {
                    *mi = t;
                    nuse[a]--;
                    nuse[x]++;
                    nf++;
                }
            }
        }
        if (mi->guard < 0 && mi->nop == 3 && !strcmp(mi->text, "IADD \1" "0, \1" "1, \1" "2") && mi->op[0].def == 1 && !mi->op[1].def && !mi->op[2].def &&
            !mi->op[0].half && o->vkind[mi->op[0].v] == PX_R_B32) {
            int p;
            for (p = 1; p <= 2; p++) {
                int a = mi->op[p].v, x;
                long sh;
                const struct px_minsn *d;
                if (mi->op[p].half || mi->op[3 - p].v == a || nuse[a] != 1 || ndef[a] != 1 || stamp[a] != blkid || o->vkind[a] != PX_R_B32)
                    continue;
                d = &o->i[defat[a]];
                if (d->guard >= 0 || d->nop != 2 || d->op[0].def != 1 || d->op[1].def || d->op[0].half || d->op[1].half ||
                    strncmp(d->text, "SHF.L.U32 \1" "0, \1" "1, ", 18) || !(k = cl_imm(d->text + 18, &sh)) || strcmp(d->text + 18 + k, ", RZ") || sh < 1 || sh > 31)
                    continue;
                x = d->op[1].v;
                if (x == a || (stamp[x] == blkid && defat[x] > defat[a]))
                    continue;
                {
                    struct px_mop other = mi->op[3 - p];
                    mi->op[1] = d->op[1];
                    mi->op[2] = other;
                    sprintf(mi->text, "LEA \1" "0, \1" "1, \1" "2, 0x%lx", sh);
                    nuse[a] = 0;
                    nuse[x]++;
                    nf++;
                }
                break;
            }
        }
        if (mi->guard < 0 && mi->nop == 3 && !strcmp(mi->text, "IADD \1" "0, \1" "1, \1" "2") && mi->op[0].def == 1 && !mi->op[1].def && !mi->op[2].def &&
            !mi->op[0].half && o->vkind[mi->op[0].v] == PX_R_B32 && !getenv("PX_NOLEAHI")) {
            /* a word's top bits plus another: "SHF.R.U32.HI a, RZ, n, x; IADD r, a, y" -> "LEA.HI r, x, y, RZ, 32 - n",
               as ptxas has a signed division's rounding (x + (x >> 31 >>> 32 - k)): nwc's conv staging index arithmetic.
               PX_NOLEAHI */
            int p;
            for (p = 1; p <= 2; p++) {
                int a = mi->op[p].v, x;
                long sh;
                const struct px_minsn *d;
                struct px_minsn t;
                if (mi->op[p].half || mi->op[3 - p].half || mi->op[3 - p].v == a || nuse[a] != 1 || ndef[a] != 1 || stamp[a] != blkid || o->vkind[a] != PX_R_B32 ||
                    o->vkind[mi->op[3 - p].v] != PX_R_B32)
                    continue;
                d = &o->i[defat[a]];
                if (d->guard >= 0 || d->nop != 2 || d->op[0].def != 1 || d->op[1].def || d->op[0].half || d->op[1].half || d->op[0].v != a ||
                    strncmp(d->text, "SHF.R.U32.HI \1" "0, RZ, ", 21) || !(k = cl_imm(d->text + 21, &sh)) || strcmp(d->text + 21 + k, ", \1" "1") || sh < 1 || sh > 31)
                    continue;
                x = d->op[1].v;
                if (x == a || (stamp[x] == blkid && defat[x] > defat[a]) || o->vkind[x] != PX_R_B32)
                    continue;
                t = *mi;
                t.op[1] = d->op[1];
                t.op[2] = mi->op[3 - p];
                sprintf(t.text, "LEA.HI \1" "0, \1" "1, \1" "2, RZ, 0x%lx", 32 - sh);
                if (asm_ok(o, &t)) {
                    *mi = t;
                    nuse[a] = 0;
                    nuse[x]++;
                    nf++;
                }
                break;
            }
        } else if (mi->guard < 0 && mi->nop == 2 && !strncmp(mi->text, "IADD \1" "0, \1" "1, 0x", 15) && mi->op[0].def == 1 && !mi->op[1].def && !mi->op[0].half &&
                   !mi->op[1].half && o->vkind[mi->op[0].v] == PX_R_B32) {
            int a = mi->op[1].v, x;
            long c1, c2;
            const struct px_minsn *d;
            if ((k = cl_imm(mi->text + 13, &c2)) != 0 && !mi->text[13 + k] && nuse[a] == 1 && ndef[a] == 1 && stamp[a] == blkid && o->vkind[a] == PX_R_B32) {
                d = &o->i[defat[a]];
                if (d->guard < 0 && d->nop == 2 && d->op[0].def == 1 && !d->op[1].def && !d->op[0].half && !d->op[1].half &&
                    !strncmp(d->text, "IADD \1" "0, \1" "1, 0x", 15) && (k = cl_imm(d->text + 13, &c1)) != 0 && !d->text[13 + k]) {
                    x = d->op[1].v;
                    if (x != a && !(stamp[x] == blkid && defat[x] > defat[a])) {
                        mi->op[1] = d->op[1];
                        sprintf(mi->text, "IADD \1" "0, \1" "1, 0x%lx", (unsigned long)(c1 + c2) & 0xfffffffful);
                        nuse[a] = 0;
                        nuse[x]++;
                        nf++;
                    }
                }
            }
        }
        /* a shift by nothing and a 64-bit sum with nothing are copies (the first from a member of a struct
           parameter at bit 0, the second from an address with no offset): cleanup's copies take them from
           there. PX_NOFOLD0 */
        if (mi->nop == 2 && mi->op[0].def == 1 && !mi->op[1].def && !mi->op[0].half && !mi->op[1].half && !nofold0) {
            if (!strcmp(mi->text, "SHF.R.U32.HI \1" "0, RZ, 0x0, \1" "1") && o->vkind[mi->op[0].v] <= PX_R_B32 && o->vkind[mi->op[1].v] <= PX_R_B32)
                strcpy(mi->text, "MOV \1" "0, \1" "1"), nf++;
            else if (!strcmp(mi->text, "IADD.64 \1" "0, \1" "1, 0x0") && o->vkind[mi->op[0].v] == PX_R_B64 && o->vkind[mi->op[1].v] == PX_R_B64)
                strcpy(mi->text, "MOV.64 \1" "0, \1" "1"), nf++;
        }
        /* "SHF.L.U32 a, x, k, RZ; LOP3 r = y | a" is r = (x << k) + y in one instruction, LEA, where no bit
           can be set in both - the bytes of a word put together, "(b1 << 8) | b0", each from a mask, a
           byte load, a minimum with a number or a shift of one of these (kb: the bits that may be set, of
           a register written in this block). ptxas has IMAD or LEA there: 176 shifts to the left in the
           part of one of ultra's conv kernels behind its matrix products where ptxas has 109, and 559
           LOP3 for 370. The shift stays for whoever else reads it. PX_NOKB */
        if (mi->guard < 0 && mi->nop == 3 && !strcmp(mi->text, "LOP3.LUT \1" "0, \1" "1, \1" "2, RZ, 0xfc, !PT") && mi->op[0].def == 1 && !mi->op[1].def &&
            !mi->op[2].def && !mi->op[0].half && !mi->op[1].half && !mi->op[2].half && o->vkind[mi->op[0].v] == PX_R_B32 && !nokb) {
            int p;
            for (p = 2; p >= 1; p--) {
                int a = mi->op[p].v, y = mi->op[3 - p].v, x;
                long sh;
                const struct px_minsn *d;
                if (a == y || stamp[a] != blkid || stamp[y] != blkid || kbs[a] != blkid || kbs[y] != blkid || (kb[a] & kb[y]) || o->vkind[a] != PX_R_B32 ||
                    o->vkind[y] != PX_R_B32)
                    continue;
                d = &o->i[defat[a]];
                if (d->guard >= 0 || d->nop != 2 || d->op[0].def != 1 || d->op[1].def || d->op[0].half || d->op[1].half || d->op[0].v != a ||
                    strncmp(d->text, "SHF.L.U32 \1" "0, \1" "1, ", 18) || !(k = cl_imm(d->text + 18, &sh)) || strcmp(d->text + 18 + k, ", RZ") || sh < 1 || sh > 31)
                    continue;
                x = d->op[1].v;
                if (x == a || (stamp[x] == blkid && defat[x] > defat[a]) || o->vkind[x] != PX_R_B32)
                    continue;
                {
                    struct px_mop other = mi->op[3 - p];
                    mi->op[1] = d->op[1];
                    mi->op[2] = other;
                    sprintf(mi->text, "LEA \1" "0, \1" "1, \1" "2, 0x%lx", sh);
                    nuse[a]--;
                    nuse[x]++;
                    nf++;
                    nkb++;
                }
                break;
            }
        }
        /* the upper half of a word as a float: "SHF.R.U32.HI a, RZ, 0x10, x; HADD2.F32 d, -RZ, a.H0_H0" reads
           x.H1_H1, where x is not written between (PX_NOH1) */
        if (mi->nop == 2 && !strcmp(mi->text, "HADD2.F32 \1" "0, -RZ, \1" "1.H0_H0") && mi->op[0].def == 1 && !mi->op[1].def && !mi->op[1].half &&
            !getenv("PX_NOH1")) {
            int a = mi->op[1].v, x;
            const struct px_minsn *d;
            if (stamp[a] == blkid) { /* (its last write in front of here, in this block) */
                d = &o->i[defat[a]];
                if (d->guard < 0 && d->nop == 2 && d->op[0].def == 1 && d->op[0].v == a && !d->op[1].def && !d->op[0].half && !d->op[1].half &&
                    !strcmp(d->text, "SHF.R.U32.HI \1" "0, RZ, 0x10, \1" "1")) {
                    x = d->op[1].v;
                    if (x != a && !(stamp[x] == blkid && defat[x] > defat[a])) {
                        mi->op[1] = d->op[1];
                        strcpy(mi->text, "HADD2.F32 \1" "0, -RZ, \1" "1.H1_H1");
                        nuse[a]--;
                        nuse[x]++;
                        nf++;
                    }
                }
            }
        }
        /* a 64-bit product and what is added to it are one instruction, "IMAD.WIDE t, a, b, RZ; IADD.64 r, t, c"
           -> "IMAD.WIDE r, a, b, c", where the sum alone reads the product, in its block, with a and b not
           written between: ptxas has 334 of the 422 wide products of one of ufsm's forward kernels with
           something added, ours had none of 425 and 277 sums of 64 bits right behind them. PX_NOMULADD: not (bf16 conv C=64 3% faster with it, weight gradient 5%). */
        if (mi->guard < 0 && mi->nop == 3 && !strcmp(mi->text, "IADD.64 \1" "0, \1" "1, \1" "2") && mi->op[0].def == 1 && !mi->op[1].def && !mi->op[2].def &&
            !mi->op[0].half && !mi->op[1].half && !mi->op[2].half && !getenv("PX_NOMULADD")) {
            int p;
            for (p = 1; p <= 2; p++) {
                int a = mi->op[p].v, x, y, k;
                const struct px_minsn *d;
                const char *un;
                char imm[24];
                int many = 0;
                if (mi->op[3 - p].v == a || nuse[a] < 1 || ndef[a] != 1 || stamp[a] != blkid || o->vkind[a] != PX_R_B64)
                    continue;
                /* (a product that several sums read - one index into several arrays, "IMAD.WIDE t, i, 0x4, RZ; IADD.64 p, b1,
                   t; IADD.64 q, b2, t" - is a product with each of them added, where they all are sums of it: each sum
                   becomes one, the product goes when the last has, as ptxas has it - nwc's winding map kernels had 25
                   such sums each. Only with PX_MULADDN: the bases are then alive up to each sum, and where the registers
                   were short already that cost a block: three of the winding model's map kernels 1.2 to 1.3 times slower
                   with it (qd7733709a9d6ce13 10.9 ms for 8.3, RTX PRO 4000), the rest no faster) */
                if (nuse[a] > 1) {
                    int q2, z2, ns = 0;
                    if (!getenv("PX_MULADDN"))
                        continue;
                    for (q2 = 0; q2 < o->ni; q2++)
                        for (z2 = 0; z2 < o->i[q2].nop; z2++)
                            if (o->i[q2].op[z2].v == a && !o->i[q2].op[z2].def)
                                ns += !strcmp(o->i[q2].text, "IADD.64 \1" "0, \1" "1, \1" "2") && o->i[q2].guard < 0 && !o->i[q2].op[z2].half &&
                                      o->i[q2].op[3 - z2 > 0 && 3 - z2 < 3 ? 3 - z2 : 0].v != a;
                    if (ns != nuse[a])
                        continue;
                    many = 1;
                }
                d = &o->i[defat[a]];
                un = !strcmp(d->text, "IMAD.WIDE \1" "0, \1" "1, \1" "2, RZ") ? "" : !strcmp(d->text, "IMAD.WIDE.U32 \1" "0, \1" "1, \1" "2, RZ") ? ".U32" : 0;
                imm[0] = 0;
                if (!un && d->nop == 2 && !d->op[1].half) {
                    /* (and by a number: "IMAD.WIDE t, a, 0x4, RZ", an index into an array of words) */
                    const char *t0 = d->text, *q0;
                    un = !strncmp(t0, "IMAD.WIDE \1" "0, \1" "1, 0x", 18) ? "" : !strncmp(t0, "IMAD.WIDE.U32 \1" "0, \1" "1, 0x", 22) ? ".U32" : 0;
                    if (un) {
                        q0 = t0 + (un[0] ? 22 : 18);
                        k = (int)strlen(q0);
                        if (k < 6 || k > 20 || strcmp(q0 + k - 4, ", RZ"))
                            un = 0;
                        else
                            memcpy(imm, q0, (size_t)(k - 4)), imm[k - 4] = 0;
                    }
                }
                if (!un || d->guard >= 0 || d->nop != (imm[0] ? 2 : 3) || d->op[0].def != 1 || d->op[0].half || d->op[0].v != a || d->op[1].def || (!imm[0] && d->op[2].def))
                    continue;
                x = d->op[1].v, y = imm[0] ? x : d->op[2].v;
                if (x == a || y == a || (stamp[x] == blkid && defat[x] > defat[a]) || (stamp[y] == blkid && defat[y] > defat[a]))
                    continue;
                {
                    struct px_mop other = mi->op[3 - p];
                    int r = mi->op[0].v, c = other.v, early = !(stamp[c] == blkid && defat[c] > defat[a]) && mi->label < 0, q, z;
                    const char *md = getenv("PX_MULADD");
                    /* (where the product stood, if what is added was there already and the sum's register is
                       not named between: a and b are read no later than they were, and what is added no
                       longer waits for the product. Else where the sum stood - a and b live on to there;
                       PX_MULADD=1: only the first, 2: only the second) */
                    for (q = defat[a] + 1; q < j && early; q++) {
                        if (o->i[q].guard == r)
                            early = 0;
                        for (z = 0; z < o->i[q].nop; z++)
                            if (o->i[q].op[z].v == r)
                                early = 0;
                    }
                    if ((md && atoi(md) == 2) || many)
                        early = 0;
                    if (!early && md && atoi(md) == 1)
                        continue;
                    if (early) {
                        struct px_minsn *dm = &o->i[defat[a]];
                        dm->op[0] = mi->op[0];
                        if (imm[0]) {
                            dm->op[2] = other;
                            dm->nop = 3;
                            sprintf(dm->text, "IMAD.WIDE%s \1" "0, \1" "1, %s, \1" "2", un, imm);
                        } else {
                            dm->op[3] = other;
                            dm->nop = 4;
                            sprintf(dm->text, "IMAD.WIDE%s \1" "0, \1" "1, \1" "2, \1" "3", un);
                        }
                        mi->text[0] = 0;
                        mi->nop = 0;
                        defat[r] = defat[a];
                        stamp[r] = blkid;
                        nuse[a] = 0;
                        nmae++;
                    } else {
                        if (imm[0]) {
                            mi->op[1] = d->op[1];
                            mi->op[2] = other;
                            mi->nop = 3;
                            sprintf(mi->text, "IMAD.WIDE%s \1" "0, \1" "1, %s, \1" "2", un, imm);
                            nuse[a] = many ? nuse[a] - 1 : 0;
                            nuse[x]++;
                        } else {
                            mi->op[1] = d->op[1];
                            mi->op[2] = d->op[2];
                            mi->op[3] = other;
                            mi->nop = 4;
                            sprintf(mi->text, "IMAD.WIDE%s \1" "0, \1" "1, \1" "2, \1" "3", un);
                            nuse[a] = many ? nuse[a] - 1 : 0;
                            nuse[x]++;
                            nuse[y]++;
                        }
                    }
                    nf++;
                    nma++;
                }
                break;
            }
        }
        /* a comparison whose predicate is only joined to another by "and" takes that other as its last
           operand: ISETP p1, a, b; PLOP3 p0 = p0 & p1 -> ISETP p0, a, b, p0 (the first comparison stays for
           whoever else reads it; PX_NOPAND) */
        if (mi->guard < 0 && mi->nop == 3 && !strcmp(mi->text, "PLOP3.LUT \1" "0, PT, \1" "1, \1" "2, PT, 0x80, 0x8") && mi->op[0].def == 1 && !mi->op[1].def &&
            !mi->op[2].def && !nopand) {
            int p;
            for (p = 2; p >= 1; p--) {
                int pb = mi->op[p].v, x, okp = 1;
                size_t ln;
                const struct px_minsn *d;
                struct px_mop dst = mi->op[0], oth = mi->op[3 - p];
                if (stamp[pb] != blkid || pb == oth.v)
                    continue;
                d = &o->i[defat[pb]];
                ln = strlen(d->text);
                if (d->guard >= 0 || d->nop < 2 || d->nop > 3 || d->op[0].def != 1 || d->op[0].v != pb || (strncmp(d->text, "ISETP.", 6) && strncmp(d->text, "FSETP.", 6)) ||
                    !strstr(d->text, ".AND \1" "0, PT, ") || ln < 5 || strcmp(d->text + ln - 4, ", PT") || strstr(d->text, ".EX") || (strstr(d->text, "64") && !strstr(d->text, "S64.AND") && !strstr(d->text, "U64.AND")))
                    continue;
                for (x = 1; x < d->nop; x++)
                    if (d->op[x].def || d->op[x].v == dst.v || (stamp[d->op[x].v] == blkid && defat[d->op[x].v] > defat[pb]))
                        okp = 0;
                /* (the other predicate must be as it is here when the comparison is made: it is made here) */
                if (!okp)
                    continue;
                {
                    int n0 = d->nop;
                    *mi = *d;
                    mi->label = -1;
                    mi->op[0] = dst;
                    mi->op[n0] = oth;
                    mi->nop = n0 + 1;
                    sprintf(mi->text + ln - 2, "\1%d", n0);
                    for (x = 1; x < n0; x++)
                        nuse[mi->op[x].v]++;
                    nuse[pb]--;
                    npa++;
                }
                break;
            }
        }
        /* masks */
        if (mi->guard < 0 && mi->nop == 2 && mi->op[0].def == 1 && !mi->op[1].def && !mi->op[0].half && !mi->op[1].half &&
            o->vkind[mi->op[0].v] <= PX_R_B32 && o->vkind[mi->op[1].v] <= PX_R_B32 && mi->op[0].v != mi->op[1].v && !getenv("PX_NOMASKS")) {
            long m = -1;
            int a = mi->op[1].v, r = mi->op[0].v;
            if (!strcmp(mi->text, "PRMT \1" "0, \1" "1, 0x7710, RZ"))
                m = 0xffff;
            else if (!strncmp(mi->text, "LOP3.LUT \1" "0, \1" "1, ", 17) && (k = cl_imm(mi->text + 17, &m)) != 0 && !strcmp(mi->text + 17 + k, ", RZ, 0xc0, !PT"))
                ;
            else
                m = -1;
            if (m >= 0 && m <= 0x7fffffffl) {
                if (stamp[a] == blkid && mat[a] == defat[a] + 1) {
                    /* (a is a mask of x, written in this block: is x as it was?) */
                    const struct px_minsn *d = &o->i[defat[a]];
                    int x = d->op[1].v;
                    if (x != r && !(stamp[x] == blkid && defat[x] > defat[a])) {
                        m &= (long)mm[a];
                        mi->op[1] = d->op[1];
                        sprintf(mi->text, "LOP3.LUT \1" "0, \1" "1, 0x%lx, RZ, 0xc0, !PT", m);
                        nuse[a]--;
                        nuse[x]++;
                        nmk++;
                    }
                }
                mat[r] = j + 1;
                mm[r] = (int)m;
            }
        }
        /* the bits that may be set in what this instruction writes (before defat and stamp are its own) */
        if (!nokb && mi->nop >= 1 && mi->op[0].def == 1 && !mi->op[0].half && o->vkind[mi->op[0].v] <= PX_R_B32) {
            unsigned long m = 0xfffffffful;
            long c;
            int r = mi->op[0].v, known = 0;
#define KB(q_) (mi->op[q_].half || o->vkind[mi->op[q_].v] > PX_R_B32 || stamp[mi->op[q_].v] != blkid || kbs[mi->op[q_].v] != blkid ? 0xfffffffful : kb[mi->op[q_].v])
            if (mi->guard >= 0)
                ;
            else if (mi->nop == 2 && !mi->op[1].def && !strncmp(mi->text, "LOP3.LUT \1" "0, \1" "1, ", 17) && (k = cl_imm(mi->text + 17, &c)) != 0 &&
                     !strcmp(mi->text + 17 + k, ", RZ, 0xc0, !PT")) {
                m = KB(1) & ((unsigned long)c & 0xfffffffful), known = 1;
                /* (a mask that takes no bit away is a copy: the byte of an fp4 pair, masked with 0xff) */
                if (!(KB(1) & ~(unsigned long)c & 0xfffffffful) && mi->op[0].v != mi->op[1].v && o->vkind[mi->op[1].v] == PX_R_B32 && !mi->op[1].half) {
                    strcpy(mi->text, "MOV \1" "0, \1" "1");
                    nf++;
                }
            }
            else if (mi->nop == 2 && !mi->op[1].def && (!strcmp(mi->text, "PRMT \1" "0, \1" "1, 0x7710, RZ") || !strcmp(mi->text, "PRMT \1" "0, \1" "1, 0x7770, RZ"))) {
                const unsigned long w = mi->text[strlen(mi->text) - 6] == '1' ? 0xfffful : 0xfful;
                m = KB(1) & w, known = 1;
                /* (the byte or half of a value with nothing above it is a copy: cvt.u32.u8 of an fp4 pair's F2FP) */
                if (!(KB(1) & ~w & 0xfffffffful) && mi->op[0].v != mi->op[1].v && o->vkind[mi->op[1].v] <= PX_R_B32 && !mi->op[1].half &&
                    o->vkind[mi->op[0].v] == PX_R_B32 && !getenv("PX_NOPRMTCP")) {
                    strcpy(mi->text, "MOV \1" "0, \1" "1");
                    nf++;
                }
            }
            else if (mi->nop == 2 && !mi->op[1].def && !strncmp(mi->text, "SHF.L.U32 \1" "0, \1" "1, ", 18) && (k = cl_imm(mi->text + 18, &c)) != 0 &&
                     !strcmp(mi->text + 18 + k, ", RZ") && c >= 0 && c <= 31)
                m = (KB(1) << c) & 0xfffffffful, known = 1;
            else if (mi->nop == 2 && !mi->op[1].def && !strncmp(mi->text, "SHF.R.U32.HI \1" "0, RZ, ", 21) && (k = cl_imm(mi->text + 21, &c)) != 0 &&
                     !strcmp(mi->text + 21 + k, ", \1" "1") && c >= 0 && c <= 31)
                m = KB(1) >> c, known = 1;
            else if (mi->nop == 3 && !mi->op[1].def && !mi->op[2].def && !strcmp(mi->text, "LOP3.LUT \1" "0, \1" "1, \1" "2, RZ, 0xfc, !PT"))
                m = KB(1) | KB(2), known = 1;
            else if (mi->nop == 3 && !mi->op[1].def && !mi->op[2].def && !strcmp(mi->text, "LOP3.LUT \1" "0, \1" "1, \1" "2, RZ, 0xc0, !PT"))
                m = KB(1) & KB(2), known = 1;
            else if (mi->nop == 3 && !mi->op[1].def && !mi->op[2].def && !strncmp(mi->text, "LEA \1" "0, \1" "1, \1" "2, ", 16) && cl_imm(mi->text + 16, &c) &&
                     !((KB(1) << c) & 0xfffffffful & KB(2)) && c >= 0 && c <= 31)
                m = ((KB(1) << c) & 0xfffffffful) | KB(2), known = 1; /* (no bit in both: the sum has no carry) */
            else if (mi->nop == 2 && !mi->op[1].def && !strncmp(mi->text, "VIMNMX.U32 \1" "0, \1" "1, ", 19) && (k = cl_imm(mi->text + 19, &c)) != 0 &&
                     !strcmp(mi->text + 19 + k, ", PT") && c >= 0) {
                /* (the smaller of the two, without sign: nothing above the number's highest bit) */
                unsigned long t = (unsigned long)c & 0xfffffffful;
                t |= t >> 1, t |= t >> 2, t |= t >> 4, t |= t >> 8, t |= t >> 16;
                m = KB(1) & t, known = 1;
            } else if (mi->nop == 2 && !mi->op[1].def && !strcmp(mi->text, "MOV \1" "0, \1" "1"))
                m = KB(1), known = 1;
            else if (mi->nop == 1 && !strncmp(mi->text, "MOV \1" "0, 0x", 10) && cl_imm(mi->text + 8, &c) && !mi->text[8 + cl_imm(mi->text + 8, &c)])
                m = (unsigned long)c & 0xfffffffful, known = 1;
            else if (mi->nop == 3 && !strcmp(mi->text, "F2FP.SATFINITE.E2M1.F32.PACK_AB_MERGE_C \1" "0, \1" "1, \1" "2, RZ"))
                m = 0xfful, known = 1; /* (two fp4 values in a byte, the rest from the third operand: nothing) */
            else if (mi->nop >= 2 && !strncmp(mi->text, "LD", 2) && strchr(mi->text, '[')) {
                const char *sp = strchr(mi->text, ' ');
                size_t ml = sp ? (size_t)(sp - mi->text) : 0;
                if (ml > 3 && !strncmp(sp - 3, ".U8", 3))
                    m = 0xfful, known = 1;
                else if (ml > 4 && !strncmp(sp - 4, ".U16", 4))
                    m = 0xfffful, known = 1;
            }
#undef KB
            if (known)
                kb[r] = m, kbs[r] = blkid;
            else
                kbs[r] = 0;
        } else
            for (k = 0; k < mi->nop; k++)
                if (mi->op[k].def)
                    kbs[mi->op[k].v] = 0;
        for (k = 0; k < mi->nop; k++)
            if (mi->op[k].def) {
                defat[mi->op[k].v] = j;
                stamp[mi->op[k].v] = blkid;
            }
        if (mi->target >= 0 || !strcmp(mi->text, "EXIT"))
            blkid++;
    }
    free(kb);
    free(kbs);
    if (getenv("PX_FOLDLOG") && nmu)
        fprintf(stderr, "fold: %d sums of a product by a number made one IMAD\n", nmu);
    if (getenv("PX_FOLDLOG"))
        fprintf(stderr, "fold: sums of words with no bit in common %d\n", nkb);
    if (getenv("PX_FOLDLOG"))
        fprintf(stderr, "fold: %d, masks of masks %d, comparisons with and %d, products with their sum %d (%d where the product stood)\n", nf, nmk, npa, nma, nmae);
    free(nuse);
}

/* Fewer branches taken (PX_NOLAYOUT: the order as it was): a branch to a place where only a branch without a
   guard stands goes where that one goes; and after a branch without a guard comes what it goes to - the
   instructions from its label to the next that never runs on, when nothing runs into them from above and
   they are not placed yet - and the branch is none. */
static int cl_uncond(const struct px_minsn *mi)
{
    return mi->guard < 0 && !mi->fall && ((mi->target >= 0 && !strcmp(mi->text, "BRA")) || !strcmp(mi->text, "EXIT"));
}

/* The blocks in an order where every edge but a loop's way back goes forwards (PX_NOORDER: as they came; PX_ORDERLOG).
   The front end writes the body of "if (c) continue; ..." after the place it continues at, so its way back to the
   join is a branch backwards: the scheduler makes such a branch wait for everything on its way (a load of the
   staging loop of ultra's conv kernel waited 500 cycles at each), and if-conversion does not see a diamond whose
   arm stands elsewhere. Back edges are those of a depth-first walk from the entry (to a block on the walk's
   stack); the others make a graph without cycles, whose blocks are placed in an order of it: after a block, the
   one it falls into when all that comes into it is placed, else what its branch goes to, else of the blocks
   whose predecessors are placed the first in the old order. A block that fell into one placed elsewhere gets a
   branch; a branch on a condition to the block placed next is turned round. Blocks no walk reaches keep their
   order at the end. */
static void cl_order(struct px_mfunc *o)
{
    int ni = o->ni, nb = 0, i, b, k, n2 = 0, nmoved = 0, ninv = 0, nadd = 0, sp, cur;
    int *blk, *first, *last, *lab2blk, *s0, *s1, *npred, *ord, *state, *stk, *it, *pos;
    unsigned char *back0, *back1, *placed;
    struct px_minsn *nw;
    if (getenv("PX_NOORDER") || ni < 3)
        return;
    /* (only plain branches and EXIT end blocks here: anything else with a target - calls, indirect branches -
       and the order stays; WARPSYNC.COLLECTIVE's target is the place right after its ENDCOLLECTIVE, which the
       block falls into: it ends no block) */
    for (i = 0; i < ni; i++) {
        const struct px_minsn *mi = &o->i[i];
        if ((mi->target >= 0 && ((strcmp(mi->text, "BRA") && !mi->fall) || mi->target >= o->nlab)) || strstr(mi->text, "CALL") || !strncmp(mi->text, "RET", 3) ||
            !strncmp(mi->text, "BRX", 3) || !strncmp(mi->text, "JMX", 3)) {
            if (getenv("PX_ORDERLOG"))
                fprintf(stderr, "order: kept for %s (target %d of %d, fall %d)\n", mi->text, mi->target, o->nlab, mi->fall);
            return;
        }
    }
    blk = (int *)malloc((size_t)(ni + 1) * sizeof(int));
    for (i = 0; i < ni; i++) {
        if (i && (o->i[i].label >= 0 || (o->i[i - 1].target >= 0 && !o->i[i - 1].fall) || !strcmp(o->i[i - 1].text, "EXIT")))
            nb++;
        blk[i] = nb;
    }
    nb++;
    first = (int *)malloc((size_t)(10 * nb + 10) * sizeof(int));
    last = first + nb + 1, s0 = last + nb + 1, s1 = s0 + nb + 1, npred = s1 + nb + 1, ord = npred + nb + 1, state = ord + nb + 1, stk = state + nb + 1,
    it = stk + nb + 1, pos = it + nb + 1;
    back0 = (unsigned char *)calloc((size_t)3 * nb + 3, 1);
    back1 = back0 + nb + 1, placed = back1 + nb + 1;
    lab2blk = (int *)malloc((size_t)(o->nlab + 1) * sizeof(int));
    for (i = 0; i < o->nlab; i++)
        lab2blk[i] = -1;
    for (i = 0; i < ni; i++) {
        if (!i || blk[i] != blk[i - 1])
            first[blk[i]] = i;
        last[blk[i]] = i;
        if (o->i[i].label >= 0 && o->i[i].label < o->nlab)
            lab2blk[o->i[i].label] = blk[i];
    }
    for (b = 0; b < nb; b++) {
        const struct px_minsn *m = &o->i[last[b]];
        int u = (m->target >= 0 || !strcmp(m->text, "EXIT")) && m->guard < 0;
        s0[b] = !u && b + 1 < nb ? b + 1 : -1;
        s1[b] = m->target >= 0 ? lab2blk[m->target] : -1;
        if (m->target >= 0 && s1[b] < 0) {
            if (getenv("PX_ORDERLOG"))
                fprintf(stderr, "order: kept, a branch to label %d, not placed\n", m->target);
            goto out; /* (a branch to a label not placed) */
        }
        if (s1[b] == s0[b])
            s1[b] = -1;
    }
    /* the walk: state 1 on the stack, 2 done; an edge to a block on the stack is a back edge */
    sp = 0;
    stk[sp] = 0, it[sp++] = 0, state[0] = 1;
    for (b = 1; b < nb; b++)
        state[b] = 0;
    while (sp) {
        int x = stk[sp - 1], y = -1, which = it[sp - 1]++;
        if (which == 0)
            y = s0[x];
        else if (which == 1)
            y = s1[x];
        else {
            state[x] = 2, sp--;
            continue;
        }
        if (y < 0)
            continue;
        if (state[y] == 1)
            (which == 0 ? back0 : back1)[x] = 1;
        else if (!state[y])
            state[y] = 1, stk[sp] = y, it[sp++] = 0;
    }
    for (b = 0; b < nb; b++)
        npred[b] = 0;
    for (b = 0; b < nb; b++)
        if (state[b]) {
            if (s0[b] >= 0 && !back0[b])
                npred[s0[b]]++;
            if (s1[b] >= 0 && !back1[b])
                npred[s1[b]]++;
        }
    /* the order */
    cur = 0;
    for (k = 0; k < nb; k++) {
        int x = -1;
        if (k) {
            if (s0[cur] >= 0 && !back0[cur] && !placed[s0[cur]] && !npred[s0[cur]])
                x = s0[cur];
            else if (s1[cur] >= 0 && !back1[cur] && !placed[s1[cur]] && !npred[s1[cur]])
                x = s1[cur];
            else
                for (b = 0; b < nb && x < 0; b++)
                    if (state[b] && !placed[b] && !npred[b])
                        x = b;
            if (x < 0)
                break; /* (what remains is not reached) */
        } else
            x = 0;
        placed[x] = 1;
        ord[k] = x;
        if (s0[x] >= 0 && !back0[x])
            npred[s0[x]]--;
        if (s1[x] >= 0 && !back1[x])
            npred[s1[x]]--;
        cur = x;
    }
    for (b = 0; b < nb; b++)
        if (!placed[b])
            ord[k++] = b;
    for (k = 0; k < nb; k++) {
        pos[ord[k]] = k;
        if (ord[k] != k)
            nmoved++;
    }
    if (!nmoved)
        goto out;
    /* labels for the blocks a branch must now name */
    for (b = 0; b < nb; b++) {
        int need = (s0[b] >= 0 && pos[s0[b]] != pos[b] + 1) || (s1[b] >= 0 && s0[b] >= 0 && pos[s1[b]] == pos[b] + 1);
        if (need && o->i[first[s0[b]]].label < 0) {
            o->i[first[s0[b]]].label = o->nlab;
            lab2blk = (int *)realloc(lab2blk, (size_t)(o->nlab + 2) * sizeof(int));
            lab2blk[o->nlab++] = s0[b];
        }
    }
    nw = (struct px_minsn *)malloc((size_t)(ni + nb + 1) * sizeof *nw);
    for (k = 0; k < nb; k++) {
        int x = ord[k], nx = k + 1 < nb ? ord[k + 1] : -1;
        struct px_minsn *m;
        for (i = first[x]; i <= last[x]; i++)
            nw[n2++] = o->i[i];
        m = &nw[n2 - 1];
        if (s0[x] < 0 || s0[x] == nx)
            continue;
        if (s1[x] >= 0 && s1[x] == nx && m->guard >= 0 && m->target >= 0) {
            /* "@c BRA T" falling into F, with T placed next: "@!c BRA F" */
            m->gneg = (unsigned char)!m->gneg;
            m->target = o->i[first[s0[x]]].label;
            ninv++;
            continue;
        }
        memset(&nw[n2], 0, sizeof nw[n2]);
        strcpy(nw[n2].text, "BRA");
        nw[n2].guard = -1, nw[n2].label = -1, nw[n2].target = o->i[first[s0[x]]].label, nw[n2].stmt = m->stmt;
        n2++;
        nadd++;
    }
    if (getenv("PX_ORDERLOG"))
        fprintf(stderr, "order: %d blocks, %d in another place, %d branches turned round, %d added\n", nb, nmoved, ninv, nadd);
    free(o->i);
    o->i = nw;
    o->ni = n2;
out:
    free(blk), free(first), free(back0), free(lab2blk);
}

/* (moving the instructions p .. e to where the layout stands now would turn a branch forwards into one backwards: one
   not placed yet, before p in the old order, that goes into them. PX_LAYBACK: move them all the same) */
static int lay_back(const struct px_mfunc *o, const unsigned char *placed, const int *labpos, int p, int e)
{
    int x, q;
    if (getenv("PX_LAYBACK") || getenv("PX_NOORDER"))
        return 0;
    for (x = 0; x < p; x++)
        if (!placed[x] && o->i[x].target >= 0 && o->i[x].target < o->nlab && (q = labpos[o->i[x].target]) >= p && q <= e)
            return 1;
    return 0;
}

static void cl_layout(struct px_mfunc *o)
{
    int ni = o->ni, i, k, n2 = 0, nmov = 0, nthr = 0, ninv = 0, noinv = getenv("PX_NOLAYINV") != 0;
    int *labpos;
    unsigned char *placed;
    struct px_minsn *nw;
    if (getenv("PX_NOLAYOUT") || ni < 3)
        return;
    labpos = (int *)malloc((size_t)(o->nlab + 1) * sizeof(int));
    for (i = 0; i < o->nlab; i++)
        labpos[i] = -1;
    for (i = 0; i < ni; i++)
        if (o->i[i].label >= 0 && o->i[i].label < o->nlab)
            labpos[o->i[i].label] = i;
    for (i = 0; i < ni; i++) {
        struct px_minsn *mi = &o->i[i];
        if (strcmp(mi->text, "BRA") || mi->target < 0 || mi->fall)
            continue;
        for (k = 0; k < 8; k++) {
            int q = mi->target < o->nlab ? labpos[mi->target] : -1;
            if (q < 0)
                break;
            while (q < ni && !o->i[q].text[0])
                q++;
            if (q >= ni || q == i || strcmp(o->i[q].text, "BRA") || !cl_uncond(&o->i[q]) || o->i[q].target == mi->target)
                break;
            mi->target = o->i[q].target;
            nthr++;
        }
    }
    placed = (unsigned char *)calloc((size_t)ni + 1, 1);
    nw = (struct px_minsn *)malloc((size_t)(ni + 1) * sizeof *nw);
    for (i = 0; i < ni; i++) {
        int cur = i;
        if (placed[i])
            continue;
        nw[n2++] = o->i[i];
        placed[i] = 1;
        for (;;) {
            const struct px_minsn *mi = &o->i[cur];
            int p, e, x, okc = 1;
            if (strcmp(mi->text, "BRA") || !cl_uncond(mi) || mi->target >= o->nlab)
                break;
            /* "@c BRA A; BRA J" where A can come here: "@!c BRA J" and A's instructions (PX_NOLAYINV) */
            if (!noinv && n2 >= 2 && nw[n2 - 1].label < 0 && cur > 0 && !strcmp(o->i[cur - 1].text, "BRA") && o->i[cur - 1].guard >= 0 && !o->i[cur - 1].fall &&
                o->i[cur - 1].target >= 0 && o->i[cur - 1].target < o->nlab && !strcmp(nw[n2 - 2].text, "BRA") && nw[n2 - 2].guard == o->i[cur - 1].guard &&
                nw[n2 - 2].target == o->i[cur - 1].target) {
                int pa = labpos[o->i[cur - 1].target];
                if (pa > 0 && !placed[pa] && cl_uncond(&o->i[pa - 1])) {
                    for (e = pa; e < ni && !cl_uncond(&o->i[e]); e++)
                        ;
                    okc = e < ni && !(cur >= pa && cur <= e);
                    for (x = pa; x <= e && okc; x++)
                        if (placed[x])
                            okc = 0;
                    if (okc && lay_back(o, placed, labpos, pa, e))
                        okc = 0;
                    if (okc) {
                        nw[n2 - 2].target = mi->target;
                        nw[n2 - 2].gneg = (unsigned char)!nw[n2 - 2].gneg;
                        n2--;
                        for (x = pa; x <= e; x++) {
                            nw[n2++] = o->i[x];
                            placed[x] = 1;
                        }
                        ninv++;
                        cur = e;
                        continue;
                    }
                    okc = 1;
                }
            }
            p = labpos[mi->target];
            if (p <= 0 || placed[p] || !cl_uncond(&o->i[p - 1]))
                break;
            for (e = p; e < ni && !cl_uncond(&o->i[e]); e++)
                ;
            if (e >= ni || (cur >= p && cur <= e))
                break;
            for (x = p; x <= e && okc; x++)
                if (placed[x])
                    okc = 0;
            if (!okc || lay_back(o, placed, labpos, p, e))
                break;
            /* (the branch is none; a label on it stays) */
            nw[n2 - 1].text[0] = 0;
            nw[n2 - 1].target = -1;
            nw[n2 - 1].nop = 0;
            if (nw[n2 - 1].label < 0)
                n2--;
            for (x = p; x <= e; x++) {
                nw[n2++] = o->i[x];
                placed[x] = 1;
            }
            nmov++;
            cur = e;
        }
    }
    if (getenv("PX_LAYOUTLOG"))
        fprintf(stderr, "layout: %d branches go on to where the next went, %d are none, %d the other way round\n", nthr, nmov, ninv);
    free(o->i);
    o->i = nw;
    o->ni = n2;
    free(labpos);
    free(placed);
}

/* A register that is only a copy of another is that other: its readers read the source and the copy goes (PX_NOCP64;
   PX_CP64LOG). cl_coalesce takes registers of 32 bits read whole; these are the ones it leaves, nwc's winding map
   kernels 20 to 36 each (qfcb47c28a0daba76: 41 MOVs, ptxas 5):
   - 64 bits, "MOV.64 v, u" or its halves "MOV v, u; MOV v.h, u.h" (cl_gvn's copy of a value converted before);
   - a sign extension of what u's own is - "MOV v, u; SHF.R.S32.HI v.h, RZ, 0x1f, u" where u.h is "SHF.R.S32.HI u.h,
     RZ, 0x1f, u" (a cvt.s64.s32 of the same register again);
   - 32 bits from a half of 64: "MOV v, u" (cvt.u32.u64), "SHF.R.U32.HI v, RZ, 0x0, u.h" (a shift right by 0 of the
     upper half): the readers read that half.
   Where u is written once (by parts: once each half), and v only by the copy, every reader of v anywhere reads u -
   the copy reads u, so u's write comes before each of them. Else (u written more than once) only a 64-bit copy, and
   only where every reader of v is further down its block and u is not written before the last. */
struct cp64_d {
    int lo, hi, n, g; /* where the lower half (or the whole) and the upper half are written; how many writes; any under a guard */
};

static int cp64_mov(const struct px_minsn *m, int h0, int h1)
{
    return m->guard < 0 && m->nop == 2 && m->op[0].def && !m->op[1].def && m->op[0].half == h0 && m->op[1].half == h1 &&
           !strcmp(m->text, "MOV \1" "0, \1" "1");
}

static int cp64_sx(const struct px_minsn *m, int vd, int src)
{
    /* "SHF.R.S32.HI vd.h, RZ, 0x1f, src" */
    return m->guard < 0 && m->nop == 2 && m->op[0].def && m->op[0].v == vd && m->op[0].half == 1 && !m->op[1].def && m->op[1].v == src &&
           m->op[1].half == 0 && !strcmp(m->text, "SHF.R.S32.HI \1" "0, RZ, 0x1f, \1" "1");
}

/* the places a .. b in one block, v not read in it */
static int cp64_blk(const struct px_mfunc *o, const int *blk, int a, int b, int v)
{
    int j, k;
    if (a < 0 || b < a || blk[a] != blk[b])
        return 0;
    for (j = a; j <= b; j++)
        for (k = 0; k < o->i[j].nop; k++)
            if (o->i[j].op[k].v == v && !o->i[j].op[k].def)
                return 0;
    return 1;
}

static void cl_cp64(struct px_mfunc *o)
{
    int ni = o->ni, nv = o->nv, i, j, k, n = 0, n32 = 0, n2;
    int *nuse, *blk = 0, *fu, *fg;
    unsigned char *inl = 0;
    struct cp64_d *d;
    unsigned char *inpk;
    if (getenv("PX_NOCP64"))
        return;
    nuse = (int *)calloc((size_t)nv + 1, sizeof(int));
    /* (fu: the first place that reads each register by an operand, fg: by a guard - the searches below begin there, not at the
       function's first instruction; a copy's reads renamed to u move u's fu back, and nothing else here makes a read) */
    fu = (int *)malloc(((size_t)nv + 1) * 2 * sizeof(int));
    fg = fu + nv + 1;
    for (i = 0; i <= nv; i++)
        fu[i] = fg[i] = ni;
    d = (struct cp64_d *)calloc((size_t)nv + 1, sizeof *d);
    inpk = (unsigned char *)calloc((size_t)nv + 1, 1);
    for (i = 0; i < nv; i++)
        d[i].lo = d[i].hi = -1;
    for (i = 0; i < o->npack; i++) {
        inpk[o->pack[i].g] = 1;
        for (k = 0; k < o->pack[i].n; k++)
            inpk[o->pack[i].v[k]] = 1;
    }
    for (i = 0; i < ni; i++) {
        if (o->i[i].guard >= 0 && o->i[i].guard < nv) {
            nuse[o->i[i].guard]++;
            if (fg[o->i[i].guard] == ni)
                fg[o->i[i].guard] = i;
        }
        for (k = 0; k < o->i[i].nop; k++) {
            int v = o->i[i].op[k].v;
            if (v < 0 || v >= nv)
                continue;
            if (!o->i[i].op[k].def) {
                nuse[v]++;
                if (fu[v] == ni)
                    fu[v] = i;
                continue;
            }
            d[v].n++;
            d[v].g |= o->i[i].guard >= 0;
            if (o->i[i].op[k].half == 1)
                d[v].hi = i;
            else
                d[v].lo = i;
        }
    }
    /* (each place's block, and whether it is in a loop: between a label and a branch further down back to it) */
    {
        int *lab = (int *)malloc(((size_t)o->nlab + 1) * sizeof(int)), bk = 0;
        blk = (int *)malloc(((size_t)ni + 1) * sizeof(int));
        inl = (unsigned char *)calloc((size_t)ni + 1, 1);
        for (i = 0; i < o->nlab; i++)
            lab[i] = -1;
        for (i = 0; i < ni; i++) {
            if (o->i[i].label >= 0 && o->i[i].label < o->nlab)
                lab[o->i[i].label] = i, bk++;
            blk[i] = bk;
            if (o->i[i].target >= 0 || !strcmp(o->i[i].text, "EXIT"))
                bk++;
        }
        for (i = 0; i < ni; i++)
            if (o->i[i].target >= 0 && o->i[i].target < o->nlab && lab[o->i[i].target] >= 0 && lab[o->i[i].target] <= i)
                for (j = lab[o->i[i].target]; j <= i; j++)
                    inl[j] = 1;
        free(lab);
    }
#define CP64_ONCE(u_) (!d[u_].g && (o->vkind[u_] == PX_R_B64 ? (d[u_].n == 1 && d[u_].hi < 0) || (d[u_].n == 2 && d[u_].lo >= 0 && d[u_].hi >= 0 && d[u_].lo != d[u_].hi) : d[u_].n == 1) && !inpk[u_])
/* (u's value is v's wherever v is read: u written where no loop is, so never again; or u and v written in one block, v not
   read between) */
#define CP64_SAME(u_, v_, last_) (!(inl[d[u_].lo] || (d[u_].hi >= 0 && inl[d[u_].hi])) || cp64_blk(o, blk, d[u_].lo < d[u_].hi || d[u_].hi < 0 ? d[u_].lo : d[u_].hi, (last_), (v_)))
    for (i = 0; i < ni; i++) {
        struct px_minsn *a = &o->i[i];
        int v, u, uh = 0, c2 = -1, last, found = 0, ok = 1, w64 = 0, glob;
        if (a->guard >= 0 || a->nop != 2 || !a->op[0].def || a->op[1].def || a->op[0].half)
            continue;
        v = a->op[0].v, u = a->op[1].v;
        if (v == u || inpk[v] || inpk[u] || !nuse[v] || d[v].g)
            continue;
        /* 32 bits from a half of 64 */
        /* (v of 64 bits too, where only its lower half is written - by this - and read: shr.u64 of a product by 32) */
        if (o->vkind[v] != PX_R_PRED && o->vkind[u] == PX_R_B64 && d[v].n == 1 && CP64_ONCE(u) && CP64_SAME(u, v, i) &&
            (cp64_mov(a, 0, a->op[1].half) || (!strcmp(a->text, "SHF.R.U32.HI \1" "0, RZ, 0x0, \1" "1") && a->op[1].half == 1))) {
            uh = a->op[1].half;
            if (fg[v] < ni)
                ok = 0;
            for (j = fu[v]; j < ni && ok; j++)
                for (k = 0; k < o->i[j].nop; k++)
                    if (o->i[j].op[k].v == v && !o->i[j].op[k].def && o->i[j].op[k].half)
                        ok = 0;
            if (!ok)
                continue;
            for (j = fu[v]; j < ni; j++)
                for (k = 0; k < o->i[j].nop; k++)
                    if (o->i[j].op[k].v == v && !o->i[j].op[k].def) {
                        o->i[j].op[k].v = u, o->i[j].op[k].half = (unsigned char)uh, nuse[u]++;
                        if (j < fu[u])
                            fu[u] = j;
                    }
            a->text[0] = 0, a->nop = 0;
            nuse[v] = 0, d[v].n = 0;
            n32++;
            continue;
        }
        if (a->op[1].half || o->vkind[v] != PX_R_B64 || o->vkind[u] != PX_R_B64)
            continue;
        if (!strcmp(a->text, "MOV.64 \1" "0, \1" "1"))
            w64 = 1;
        else if (!cp64_mov(a, 0, 0))
            continue;
        last = i;
        if (!w64) {
            /* (the upper half's copy, or the sign extension, further down the block, with nothing between that names v or
               writes u) */
            for (j = i + 1; j < ni && o->i[j].label < 0; j++) {
                const struct px_minsn *b = &o->i[j];
                int hit = 0;
                if ((cp64_mov(b, 1, 1) && b->op[0].v == v && b->op[1].v == u) ||
                    (cp64_sx(b, v, u) && d[u].hi >= 0 && cp64_sx(&o->i[d[u].hi], u, u))) {
                    c2 = j;
                    break;
                }
                for (k = 0; k < b->nop; k++)
                    hit |= b->op[k].v == v || (b->op[k].v == u && b->op[k].def);
                if (hit || b->guard == v || b->target >= 0 || !strcmp(b->text, "EXIT"))
                    break;
            }
            if (c2 < 0)
                continue;
            last = c2;
        }
        if (d[v].n != (w64 ? 1 : 2))
            continue;
        glob = CP64_ONCE(u) && CP64_SAME(u, v, last);
        if (glob) {
            if (fg[v] < ni)
                ok = 0;
            found = nuse[v];
        } else
            /* (every reader of v after the copies in the block, u not written before the last) */
            for (j = last + 1; j < ni && ok && found < nuse[v]; j++) {
                const struct px_minsn *b = &o->i[j];
                int r = 0, wu = 0;
                if (b->label >= 0)
                    break;
                for (k = 0; k < b->nop; k++) {
                    r += b->op[k].v == v && !b->op[k].def;
                    wu |= b->op[k].v == u && b->op[k].def;
                }
                if (b->guard == v)
                    ok = 0;
                found += r;
                if (wu && found < nuse[v])
                    ok = 0; /* (u written while v is still to be read; one that reads v and writes u reads first) */
                if (b->target >= 0 || !strcmp(b->text, "EXIT"))
                    break;
            }
        if (!ok || found != nuse[v])
            continue;
        for (j = glob || fu[v] > last + 1 ? fu[v] : last + 1; j < ni && found > 0; j++)
            for (k = 0; k < o->i[j].nop; k++)
                if (o->i[j].op[k].v == v && !o->i[j].op[k].def) {
                    o->i[j].op[k].v = u, found--, nuse[u]++;
                    if (j < fu[u])
                        fu[u] = j;
                }
        a->text[0] = 0, a->nop = 0;
        if (c2 >= 0)
            o->i[c2].text[0] = 0, o->i[c2].nop = 0;
        nuse[v] = 0, d[v].n = 0;
        n++;
    }
#undef CP64_ONCE
#undef CP64_SAME
    for (i = n2 = 0; i < ni; i++)
        if (o->i[i].text[0] || o->i[i].label >= 0 || o->i[i].nop)
            { if (n2 != i) o->i[n2] = o->i[i]; n2++; }
    o->ni = n2;
    if (getenv("PX_CP64LOG") && (n || n32))
        fprintf(stderr, "cp64: %s: %d copies of 64 bits go, %d of 32 from a half\n", o->f->name, n, n32);
    free(nuse), free(d), free(inpk), free(blk), free(inl);
}

/* Registers that only hand a value on to each other by MOV become one register, and those MOVs go, when
   neither is written while the other is still to be read (a write that is the MOV between the two does not
   count: both hold the same then). That is what the front end's copies at the ends of loops and branches
   are: the sum a loop carries in one register through all of them; and a guarded vector load's registers, which
   PTX moves into others after the branch: without this every such load of a GEMM's bf16 operand went into the
   same two registers, and the MOV out of them waited for it before the next load could be issued - nwc's GEMMs
   on a bf16 operand (winding's MLP at 13829x6912x480) ran at twice ptxas's time (5.27 ms against 2.44; with it
   2.78). The fp4 wgrad kernel has half the frame operations by it (728 to 376) and 5% fewer instructions, the
   stem kernel more of both (a register made of several cannot give way in part), and neither is faster or
   slower. PX_NOCOAL: not done. Only registers of 32 bits, read and written whole; one of a vector's four may
   take single ones in, not another of a vector. */
int px_isel_nocoal, px_isel_ncoal; /* (px_cc.c's: none made one; how many were) */

static void cl_coalesce(struct px_mfunc *o)
{
    int ni = o->ni, nv = o->nv, nb = 0, nc = 0, i, k, b, ch, nm = 0;
    int *cid, *blk, *first, *last, *lab2blk, *rep_, *vof;
    unsigned char *bad, *pk;
    unsigned long *in, *out, *live, *row, *mem;
    size_t W;
    if (getenv("PX_NOCOAL") || px_isel_nocoal || ni < 3)
        return;
    cid = (int *)malloc((size_t)(nv + 1) * sizeof(int));
    bad = (unsigned char *)calloc((size_t)2 * nv + 2, 1);
    pk = bad + nv + 1;
    for (i = 0; i < o->npack; i++) {
        bad[o->pack[i].g] = 1;
        for (k = 0; k < o->pack[i].n; k++)
            pk[o->pack[i].v[k]] = 1;
    }
    for (i = 0; i < nv; i++) {
        cid[i] = -1;
        if (o->vkind[i] > PX_R_B32 && o->vkind[i] != PX_R_F32)
            bad[i] = 1;
    }
    for (i = 0; i < ni; i++)
        for (k = 0; k < o->i[i].nop; k++)
            if (o->i[i].op[k].half || o->i[i].op[k].def == 2 || o->i[i].op[k].def == 3)
                bad[o->i[i].op[k].v] = 1;
#define CO_COPY(mi) ((mi)->guard < 0 && (mi)->nop == 2 && (mi)->op[0].def == 1 && !(mi)->op[1].def && !strcmp((mi)->text, "MOV \1" "0, \1" "1") && \
                     !bad[(mi)->op[0].v] && !bad[(mi)->op[1].v] && (mi)->op[0].v != (mi)->op[1].v)
    for (i = 0; i < ni; i++) {
        const struct px_minsn *mi = &o->i[i];
        if (CO_COPY(mi))
            for (k = 0; k < 2; k++)
                if (cid[mi->op[k].v] < 0)
                    cid[mi->op[k].v] = nc++;
    }
    if (nc < 2) {
        free(cid);
        free(bad);
        return;
    }
    W = ((size_t)nc + 63) / 64;
    vof = (int *)malloc((size_t)nc * 2 * sizeof(int));
    rep_ = vof + nc;
    for (i = 0; i < nv; i++)
        if (cid[i] >= 0)
            vof[cid[i]] = i;
    blk = (int *)malloc((size_t)(ni + 1) * sizeof(int));
    for (i = 0; i < ni; i++) {
        if (i && (o->i[i].label >= 0 || o->i[i - 1].target >= 0 || !strcmp(o->i[i - 1].text, "EXIT")))
            nb++;
        blk[i] = nb;
    }
    nb++;
    first = (int *)malloc((size_t)(2 * nb + 2) * sizeof(int));
    last = first + nb + 1;
    lab2blk = (int *)malloc((size_t)(o->nlab + 1) * sizeof(int));
    for (i = 0; i < o->nlab; i++)
        lab2blk[i] = -1;
    for (i = 0; i < ni; i++) {
        if (!i || blk[i] != blk[i - 1])
            first[blk[i]] = i;
        last[blk[i]] = i;
        if (o->i[i].label >= 0 && o->i[i].label < o->nlab)
            lab2blk[o->i[i].label] = blk[i];
    }
    in = (unsigned long *)calloc(((size_t)2 * nb + 1 + 2 * (size_t)nc) * W, sizeof *in);
    out = in + (size_t)nb * W, live = out + (size_t)nb * W, row = live + W, mem = row + (size_t)nc * W;
#define CO_BIT(p, x) ((p)[(x) >> 6] >> ((x) & 63) & 1ul)
#define CO_SET(p, x) ((p)[(x) >> 6] |= 1ul << ((x) & 63))
#define CO_CLR(p, x) ((p)[(x) >> 6] &= ~(1ul << ((x) & 63)))
    /* (one step back over an instruction: what it writes whole and without a guard is not wanted before it,
       what it reads is; with pass set, every write is set against what is wanted behind it) */
#define CO_BACK(pass) do { \
        const struct px_minsn *mi_ = &o->i[i]; \
        int k_; \
        for (k_ = 0; k_ < mi_->nop; k_++) \
            if (mi_->op[k_].def && cid[mi_->op[k_].v] >= 0) { \
                int d_ = cid[mi_->op[k_].v]; \
                if (pass) { \
                    size_t y_; \
                    for (y_ = 0; y_ < W; y_++) \
                        row[(size_t)d_ * W + y_] |= live[y_]; \
                } \
                if (mi_->guard < 0 || mi_->op[k_].def == 4) \
                    CO_CLR(live, d_); \
            } \
        if (mi_->guard >= 0 && cid[mi_->guard] >= 0) \
            CO_SET(live, cid[mi_->guard]); \
        for (k_ = 0; k_ < mi_->nop; k_++) \
            if (!mi_->op[k_].def && cid[mi_->op[k_].v] >= 0) \
                CO_SET(live, cid[mi_->op[k_].v]); \
    } while (0)
    {
        do {
            ch = 0;
            for (b = nb - 1; b >= 0; b--) {
                const struct px_minsn *l = &o->i[last[b]];
                int unc = l->guard < 0 && !l->fall && (l->target >= 0 || !strcmp(l->text, "EXIT"));
                size_t y;
                memset(live, 0, W * sizeof *live);
                if (!unc && b + 1 < nb)
                    for (y = 0; y < W; y++)
                        live[y] |= in[(size_t)(b + 1) * W + y];
                if (l->target >= 0 && l->target < o->nlab && lab2blk[l->target] >= 0)
                    for (y = 0; y < W; y++)
                        live[y] |= in[(size_t)lab2blk[l->target] * W + y];
                memcpy(out + (size_t)b * W, live, W * sizeof *live);
                for (i = last[b]; i >= first[b]; i--)
                    CO_BACK(0);
                if (memcmp(live, in + (size_t)b * W, W * sizeof *live)) {
                    memcpy(in + (size_t)b * W, live, W * sizeof *live);
                    ch = 1;
                }
            }
        } while (ch);
        /* against each other: a write of d while s is wanted behind it - but not by MOV d, s */
        for (b = 0; b < nb; b++) {
            memcpy(live, out + (size_t)b * W, W * sizeof *live);
            for (i = last[b]; i >= first[b]; i--) {
                const struct px_minsn *mi = &o->i[i];
                if (CO_COPY(mi)) {
                    /* (the copy: d against all wanted behind it but s) */
                    int d = cid[mi->op[0].v], sv = cid[mi->op[1].v];
                    size_t y;
                    int was = (int)CO_BIT(live, sv);
                    CO_CLR(live, sv);
                    for (y = 0; y < W; y++)
                        row[(size_t)d * W + y] |= live[y];
                    if (was)
                        CO_SET(live, sv);
                    CO_CLR(live, d);
                    CO_SET(live, sv);
                } else
                    CO_BACK(1);
            }
        }
    }
    /* (both ways) */
    for (i = 0; i < nc; i++)
        for (k = 0; k < nc; k++)
            if (CO_BIT(row + (size_t)i * W, k))
                CO_SET(row + (size_t)k * W, i);
    for (i = 0; i < nc; i++) {
        rep_[i] = i;
        CO_SET(mem + (size_t)i * W, i);
        CO_CLR(row + (size_t)i * W, i);
    }
    for (i = 0; i < ni; i++) {
        const struct px_minsn *mi = &o->i[i];
        int a, c;
        size_t y;
        if (!CO_COPY(mi))
            continue;
        a = cid[mi->op[0].v], c = cid[mi->op[1].v];
        while (rep_[a] != a)
            a = rep_[a];
        while (rep_[c] != c)
            c = rep_[c];
        if (a == c)
            continue;
        for (y = 0; y < W; y++)
            if (row[(size_t)a * W + y] & mem[(size_t)c * W + y])
                break;
        if (y < W)
            continue;
        /* (the one of a vector keeps its name; two of vectors stay two) */
        {
            int pa = 0, pc = 0, x;
            for (x = 0; x < nc; x++) {
                if (CO_BIT(mem + (size_t)a * W, x) && pk[vof[x]])
                    pa = 1;
                if (CO_BIT(mem + (size_t)c * W, x) && pk[vof[x]])
                    pc = 1;
            }
            if (pa && pc)
                continue;
            if (pc) {
                x = a, a = c, c = x;
            }
        }
        rep_[c] = a;
        for (y = 0; y < W; y++) {
            row[(size_t)a * W + y] |= row[(size_t)c * W + y];
            mem[(size_t)a * W + y] |= mem[(size_t)c * W + y];
        }
        /* (who was against c is against a) */
        {
            int x;
            for (x = 0; x < nc; x++)
                if (CO_BIT(row + (size_t)a * W, x))
                    CO_SET(row + (size_t)x * W, a);
        }
        nm++;
    }
    if (nm) {
        /* the names: of a set, the one of a vector if it has one, else its first */
        int *name = (int *)malloc((size_t)nc * sizeof(int));
        for (i = 0; i < nc; i++)
            name[i] = -1;
        for (i = 0; i < nc; i++) {
            int r = i;
            while (rep_[r] != r)
                r = rep_[r];
            if (name[r] < 0 || pk[vof[i]])
                name[r] = vof[i];
        }
        for (i = 0; i < ni; i++) {
            struct px_minsn *mi = &o->i[i];
            for (k = 0; k < mi->nop; k++)
                if (cid[mi->op[k].v] >= 0) {
                    int r = cid[mi->op[k].v];
                    while (rep_[r] != r)
                        r = rep_[r];
                    mi->op[k].v = name[r];
                }
            if (mi->guard < 0 && mi->nop == 2 && mi->op[0].def == 1 && !mi->op[1].def && mi->op[0].v == mi->op[1].v && !mi->op[0].half && !mi->op[1].half &&
                !strcmp(mi->text, "MOV \1" "0, \1" "1")) {
                mi->text[0] = 0;
                mi->nop = 0;
            }
        }
        free(name);
        /* (the places of labels stay; the rest of the emptied ones goes) */
        for (i = 0, k = 0; i < ni; i++)
            if (o->i[i].text[0] || o->i[i].label >= 0)
                { if (k != i) o->i[k] = o->i[i]; k++; }
        o->ni = k;
    }
    px_isel_ncoal += nm;
    if (getenv("PX_COALLOG"))
        fprintf(stderr, "coalesce: %d registers in copies, %d made one with another\n", nc, nm);
#undef CO_COPY
#undef CO_BIT
#undef CO_SET
#undef CO_CLR
#undef CO_BACK
    free(cid);
    free(bad);
    free(vof);
    free(blk);
    free(first);
    free(lab2blk);
    free(in);
}

/* The same computation in a block that every way here has passed is not made again (PX_NOGVN: is): an
   instruction that only computes, without a guard, into a register of 32 bits (no predicate: there are
   seven, and one kept alive longer may be one too many) that nothing else writes, from registers that are each written once in the function, is the same as an earlier one with
   the same text and the same registers in a block that dominates its own (or before it in its block) - its
   register is then the earlier one's wherever it is read, and it goes. Until nothing changes: what read
   two registers that are one now may be the same as another. Not across more than PX_GVNMAX instructions
   (400): a value kept alive over a long way costs a register there. */
/* (a 64-bit value that is a sum of 64-bit registers, or a parameter of the kernel from the bank - the bank
   is not written: values like the others where the register is written whole and once. PTX has
   "cvta.to.local.u64 b, a" in front of every load from a local array, a load from the bank and a sum each
   time: 24 of each in the inner loop of ufsm's fp4 wgrad kernel. PX_NOGVN64) */
static int gvn_wide(const struct px_minsn *mi)
{
    if (getenv("PX_NOGVN64") || px_isel_safe || mi->target >= 0)
        return 0;
    if (!strncmp(mi->text, "IADD.64 \1" "0, ", 12) && !strchr(mi->text, '[') && !strstr(mi->text, "UR"))
        return 1;
    /* (a comparison of 64-bit values into a predicate: nwc's quantising epilogues compare the same row index with
       the tile's bound 32 times; PX_NOGVNCMP64) */
    if (!strncmp(mi->text, "ISETP.", 6) && (strstr(mi->text, ".S64.") || strstr(mi->text, ".U64.")) && !strchr(mi->text, '[') &&
        !strstr(mi->text, "UR") && !strstr(mi->text, ".EX") && !getenv("PX_NOGVNCMP64"))
        return 2;
    return mi->nop == 1 && !strncmp(mi->text, "LDC.64 \1" "0, c[0x0][0x", 20);
}

static void cl_gvn(struct px_mfunc *o)
{
    int nv = o->nv, i, k, round, total = 0;
    int far = getenv("PX_GVNMAX") ? atoi(getenv("PX_GVNMAX")) : 400;
    int *ndef, *ren;
    unsigned char *pk;
    if (getenv("PX_NOGVN") || o->ni < 4)
        return;
    ndef = (int *)calloc((size_t)(nv + 1) * 2, sizeof(int));
    ren = ndef + nv + 1;
    pk = (unsigned char *)calloc((size_t)nv + 1, 1);
    for (i = 0; i < o->npack; i++) {
        pk[o->pack[i].g] = 1;
        for (k = 0; k < o->pack[i].n; k++)
            pk[o->pack[i].v[k]] = 1;
    }
    for (i = 0; i < o->ni; i++)
        for (k = 0; k < o->i[i].nop; k++)
            if (o->i[i].op[k].def) {
                ndef[o->i[i].op[k].v]++;
                if (o->i[i].op[k].half || o->i[i].op[k].def != 1 || o->i[i].guard >= 0)
                    ndef[o->i[i].op[k].v] += 2;
            }
    for (round = 0; round < 6; round++) {
        int ni = o->ni, nb = 0, b, again, nrm = 0, nh, *blk, *first, *last, *lab2blk, *pc, *pl, *fill, *head, *next;
        unsigned char *reach;
        unsigned long *dm, *td, *hv;
        size_t W;
        blk = (int *)malloc((size_t)(ni + 1) * sizeof(int));
        for (i = 0; i < ni; i++) {
            if (i && (o->i[i].label >= 0 || o->i[i - 1].target >= 0 || !strcmp(o->i[i - 1].text, "EXIT")))
                nb++;
            blk[i] = nb;
        }
        nb++;
        W = ((size_t)nb + 63) / 64;
        first = (int *)malloc((size_t)(6 * nb + 16) * sizeof(int));
        last = first + nb + 1, pc = last + nb + 1, pl = pc + nb + 2, fill = pl + 2 * nb + 2;
        lab2blk = (int *)malloc((size_t)(o->nlab + 1) * sizeof(int));
        reach = (unsigned char *)calloc((size_t)nb + 1, 1);
        dm = (unsigned long *)malloc(((size_t)nb + 2) * W * sizeof *dm);
        td = dm + ((size_t)nb + 1) * W;
        for (i = 0; i < o->nlab; i++)
            lab2blk[i] = -1;
        for (i = 0; i < ni; i++) {
            if (!i || blk[i] != blk[i - 1])
                first[blk[i]] = i;
            last[blk[i]] = i;
            if (o->i[i].label >= 0 && o->i[i].label < o->nlab)
                lab2blk[o->i[i].label] = blk[i];
        }
#define GV_SUCC(b_, s0, s1) do { const struct px_minsn *m_ = &o->i[last[b_]]; int u_ = (m_->target >= 0 || !strcmp(m_->text, "EXIT")) && m_->guard < 0 && !m_->fall; \
        s0 = !u_ && (b_) + 1 < nb ? (b_) + 1 : -1; s1 = m_->target >= 0 && m_->target < o->nlab ? lab2blk[m_->target] : -1; } while (0)
        for (b = 0; b <= nb; b++)
            pc[b] = 0;
        for (b = 0; b < nb; b++) {
            int s0, s1;
            GV_SUCC(b, s0, s1);
            if (s0 >= 0)
                pc[s0 + 1]++;
            if (s1 >= 0)
                pc[s1 + 1]++;
        }
        for (b = 0; b < nb; b++)
            pc[b + 1] += pc[b];
        for (b = 0; b < nb; b++)
            fill[b] = pc[b];
        for (b = 0; b < nb; b++) {
            int s0, s1;
            GV_SUCC(b, s0, s1);
            if (s0 >= 0)
                pl[fill[s0]++] = b;
            if (s1 >= 0)
                pl[fill[s1]++] = b;
        }
        /* (reached: in the order of the blocks, by going round) */
        reach[0] = 1;
        do {
            again = 0;
            for (b = 0; b < nb; b++)
                if (reach[b]) {
                    int s0, s1;
                    GV_SUCC(b, s0, s1);
                    if (s0 >= 0 && !reach[s0])
                        reach[s0] = 1, again = 1;
                    if (s1 >= 0 && !reach[s1])
                        reach[s1] = 1, again = 1;
                }
        } while (again);
#undef GV_SUCC
        memset(dm, 0xff, (size_t)nb * W * sizeof *dm);
        memset(dm, 0, W * sizeof *dm);
        dm[0] = 1;
        do {
            again = 0;
            for (b = 1; b < nb; b++) {
                size_t x;
                int e;
                if (!reach[b])
                    continue;
                memset(td, 0xff, W * sizeof *td);
                for (e = pc[b]; e < pc[b + 1]; e++)
                    if (reach[pl[e]])
                        for (x = 0; x < W; x++)
                            td[x] &= dm[(size_t)pl[e] * W + x];
                td[(size_t)b / 64] |= 1ul << (b % 64);
                if (memcmp(td, dm + (size_t)b * W, W * sizeof *td)) {
                    memcpy(dm + (size_t)b * W, td, W * sizeof *td);
                    again = 1;
                }
            }
        } while (again);
        /* by a hash of the text and the registers: the earlier ones with the same */
        nh = 1;
        while (nh < 2 * ni)
            nh *= 2;
        head = (int *)malloc((size_t)(nh + ni + 2) * sizeof(int));
        next = head + nh;
        hv = (unsigned long *)malloc((size_t)(ni + 1) * sizeof *hv);
        for (i = 0; i < nh; i++)
            head[i] = -1;
        for (i = 0; i < nv; i++)
            ren[i] = -1;
        for (i = 0; i < ni; i++) {
            struct px_minsn *mi = &o->i[i];
            unsigned long h = 5381;
            const char *q;
            int v, ok = 1, j;
            next[i] = -1;
            /* (what an earlier one of this round was made the same as: by its new name) */
            for (k = 0; k < mi->nop; k++)
                if (!mi->op[k].def && ren[mi->op[k].v] >= 0)
                    mi->op[k].v = ren[mi->op[k].v];
            if (mi->guard >= 0 && ren[mi->guard] >= 0)
                mi->guard = ren[mi->guard];
            if (!reach[blk[i]] || !mi->text[0] || mi->guard >= 0 || mi->label >= 0 || mi->nop < 1 || !mi->op[0].def ||
                /* (a load from the bank of constants at a number is a computation too: the bank is not written) */
                !(plain(mi) || gvn_wide(mi) || (mi->nop == 1 && !strncmp(mi->text, "LDC \1" "0, c[0x3][0x", 17) && !getenv("PX_NOGVNLDC"))))
                continue;
            v = mi->op[0].v;
            if (ndef[v] != 1 || pk[v] || (o->vkind[v] > PX_R_B32 && o->vkind[v] != PX_R_F32 && !(o->vkind[v] == PX_R_B64 && gvn_wide(mi)) &&
                                          !(o->vkind[v] == PX_R_PRED && !px_isel_safe && !px_isel_nopweb && px_pweb_on())))
                continue;
            for (k = 1; k < mi->nop && ok; k++)
                if (mi->op[k].def || mi->op[k].half || ndef[mi->op[k].v] != 1 || mi->op[k].v == v)
                    ok = 0;
            if (!ok)
                continue;
            for (q = mi->text; *q; q++)
                h = h * 33 + (unsigned char)*q;
            for (k = 1; k < mi->nop; k++)
                h = h * 33 + (unsigned long)mi->op[k].v;
            hv[i] = h;
            for (j = head[h & (unsigned long)(nh - 1)]; j >= 0; j = next[j]) {
                const struct px_minsn *mj = &o->i[j];
                if (hv[j] != h || mj->nop != mi->nop || strcmp(mj->text, mi->text) || o->vkind[mj->op[0].v] != o->vkind[v] || i - j > far ||
                    (o->vkind[v] == PX_R_PRED && i - j > (getenv("PX_GVNPRED") ? atoi(getenv("PX_GVNPRED")) : 64)))
                    continue;
                for (k = 1; k < mi->nop; k++)
                    if (mj->op[k].v != mi->op[k].v)
                        break;
                if (k < mi->nop)
                    continue;
                if (blk[j] != blk[i] && !(dm[(size_t)blk[i] * W + (size_t)blk[j] / 64] >> (blk[j] % 64) & 1))
                    continue;
                break;
            }
            if (j >= 0) {
                if (getenv("PX_GVNLOG") && atoi(getenv("PX_GVNLOG")) > 1)
                    fprintf(stderr, "gvn: %d V%d (%s) is %d V%d\n", i, v, mi->text, j, o->i[j].op[0].v);
                ren[v] = o->i[j].op[0].v;
                mi->text[0] = 0;
                mi->nop = 0;
                nrm++;
            } else {
                next[i] = head[h & (unsigned long)(nh - 1)];
                head[h & (unsigned long)(nh - 1)] = i;
            }
        }
        if (nrm) {
            /* (the readers that stand before the one that went, in the order of the text: a loop's) */
            for (i = 0; i < ni; i++) {
                struct px_minsn *mi = &o->i[i];
                for (k = 0; k < mi->nop; k++)
                    if (!mi->op[k].def && ren[mi->op[k].v] >= 0)
                        mi->op[k].v = ren[mi->op[k].v];
                if (mi->guard >= 0 && ren[mi->guard] >= 0)
                    mi->guard = ren[mi->guard];
            }
            for (i = 0, k = 0; i < ni; i++)
                if (o->i[i].text[0] || o->i[i].label >= 0 || o->i[i].target >= 0)
                    { if (k != i) o->i[k] = o->i[i]; k++; }
            o->ni = k;
        }
        total += nrm;
        free(blk);
        free(first);
        free(lab2blk);
        free(reach);
        free(dm);
        free(head);
        free(hv);
        if (!nrm)
            break;
    }
    if (getenv("PX_GVNLOG"))
        fprintf(stderr, "gvn: %d instructions were made before\n", total);
    free(ndef);
    free(pk);
}

/* Is half h of register v read after instruction i - by name, or whole by a 64-bit instruction - before an
   instruction of the block writes it (unguarded, not by parts)? The block's end: what cleanup's liveness says
   (the caller's). For the low half's write that takes back its mark: cleanup's units count a write of a half by
   an instruction that is not plain() as no write ("MUFU.RCP64H Vh" after "MOV V, x" in a double's division), and
   the mark would go for nothing there (11% of cached kernels' cubins changed, none for a read). */
static int cl_op64(const struct px_minsn *mi)
{
    char m[40];
    int n = 0;
    const char *p = mi->text;
    while (*p && *p != ' ' && n < 39)
        m[n++] = *p++;
    m[n] = 0;
    return strstr(m, "64") || strstr(m, "WIDE") || strstr(m, "128") || strstr(m, "MMA") || strstr(m, "LDSM") || m[0] == 'D' ||
           !strncmp(m, "CS2R", 4);
}

static int cl_halfread(const struct px_mfunc *o, const int *blk, int i, int ni, int v, int h)
{
    int j, q;
    for (j = i + 1; j < ni && blk[j] == blk[i]; j++) {
        const struct px_minsn *m = &o->i[j];
        int w64 = cl_op64(m), wr = 0;
        for (q = 0; q < m->nop; q++)
            if (m->op[q].v == v && !m->op[q].def && (m->op[q].half == h || w64))
                return 1;
        for (q = 0; q < m->nop; q++)
            if (m->op[q].v == v && m->op[q].def && m->op[q].def != 3 && m->guard < 0 && (m->op[q].half == h || (w64 && !m->op[q].half)))
                wr = 1;
        if (wr)
            return 0;
    }
    return 1;
}

#define CL_NAV 1024
/* "t = a + b; d = SEL(t, a, P)" is "@P a = a + b" with a for d everywhere after, as ptxas has the two
   corrections of a division and its sign: one instruction for two and one register for three. For any
   instruction that only computes the register t, read by the SEL alone, in the SEL's straight line; it moves
   to the SEL's place (what it reads is not written between). d is written here alone, so every reader of it
   comes after this SEL on every way. And a must be free for it: either a is written and read in this
   straight line only, before the SEL - then it is written again only by running the line, which ends in the
   SEL once more - or (registers of 32 bits) a is dead behind the SEL and d is dead wherever a is written
   (cl_livein; what a round has changed waits for the next). FSEL the same, and SEL.64 for an instruction
   that writes both halves, the first way only. PX_NOSELFOLD; PX_SELFOLDB=0: the first way only;
   PX_SELFOLDLOG. */
static int sf_live(const struct px_mfunc *o, const unsigned *lin, const int *blk, int w, const int *labpos, int x, int v)
{
    int ni = o->ni, i, k;
    const struct px_minsn *mi = 0;
    for (i = x + 1; i < ni && blk[i] == blk[x]; i++) {
        int wr = 0;
        mi = &o->i[i];
        if (mi->guard == v)
            return 1;
        for (k = 0; k < mi->nop; k++)
            if (mi->op[k].v == v) {
                if (!mi->op[k].def || mi->op[k].def != 1 || mi->op[k].half || mi->guard >= 0)
                    return 1;
                wr = 1;
            }
        if (wr)
            return 0;
    }
    mi = &o->i[i - 1];
    if (mi->target >= 0) {
        if (mi->target >= o->nlab || labpos[mi->target] < 0)
            return 1;
        if (lin[(size_t)blk[labpos[mi->target]] * (size_t)w + (size_t)(v >> 5)] >> (v & 31) & 1)
            return 1;
    }
    if (((mi->target >= 0 || !strcmp(mi->text, "EXIT")) && mi->guard < 0 && !mi->fall) || i >= ni)
        return 0;
    return (int)(lin[(size_t)blk[i] * (size_t)w + (size_t)(v >> 5)] >> (v & 31) & 1);
}

/* "ISETP.LT P, a, b; SEL d, a, b, P" - a comparison and the choice of one of the two it compared - is the smaller or
   the larger of them: VIMNMX (IMNMX before sm_100), one instruction of the integer pipe where the pair waits on a
   predicate (sm_86: 4.1 clocks a step for 11.3). LT, LE, GT, GE, signed or not; the SEL in the same straight line,
   nothing between writing a, b or P. The ISETP stays for its other readers, if any (PX_NOMINMAX; PX_MINMAXLOG). */
static void cl_minmax(struct px_mfunc *o)
{
    int ni = o->ni, i, j, n = 0, ngone = 0, *dpos, *nrd;
    if (getenv("PX_NOMINMAX") || ni < 2)
        return;
    dpos = (int *)malloc(((size_t)o->nv + 1) * 2 * sizeof(int));
    nrd = dpos + o->nv + 1;
    for (i = 0; i <= o->nv; i++)
        dpos[i] = -1;
    for (j = 1; j < ni; j++) {
        struct px_minsn *sel = &o->i[j];
        const char *t;
        int inv, P, x, y, a = -1, b = -1, lt = 0, u = 0, k, smaller;
        if (strncmp(sel->text, "SEL \1" "0, \1" "1, \1" "2, ", 16) || sel->nop != 4 || sel->guard >= 0 || !sel->op[0].def || sel->op[0].half ||
            sel->op[1].half || sel->op[2].half)
            continue;
        if (!strcmp(sel->text + 16, "\1" "3"))
            inv = 0;
        else if (!strcmp(sel->text + 16, "!\1" "3"))
            inv = 1;
        else
            continue;
        P = sel->op[3].v, x = sel->op[1].v, y = sel->op[2].v;
        if (o->vkind[P] != PX_R_PRED || x == y || cl_width(o->vkind[sel->op[0].v]) != 1)
            continue;
        /* back along the straight line to P's write */
        for (i = j - 1; i >= 0; i--) {
            const struct px_minsn *mi = &o->i[i];
            int w = 0;
            if (mi->target >= 0 || strstr(mi->text, "CALL"))
                break;
            for (k = 0; k < mi->nop; k++)
                if (mi->op[k].def && (mi->op[k].v == P || mi->op[k].v == x || mi->op[k].v == y))
                    w |= mi->op[k].v == P ? 1 : 2;
            if (w & 1) {
                if (w == 1 && mi->guard < 0 && mi->nop == 3 && !strncmp(mi->text, "ISETP.", 6) && !mi->op[1].half && !mi->op[2].half) {
                    t = mi->text + 6;
                    lt = !strncmp(t, "LT", 2) || !strncmp(t, "LE", 2) ? 1 : !strncmp(t, "GT", 2) || !strncmp(t, "GE", 2) ? 0 : -1;
                    t += 2;
                    u = !strncmp(t, ".U32", 4);
                    if (u)
                        t += 4;
                    if (lt >= 0 && !strcmp(t, ".AND \1" "0, PT, \1" "1, \1" "2, PT"))
                        a = mi->op[1].v, b = mi->op[2].v, dpos[P] = i;
                }
                break;
            }
            if (w || mi->label >= 0)
                break;
        }
        if (a < 0 || !((x == a && y == b) || (x == b && y == a)) || cl_width(o->vkind[a]) != 1 || cl_width(o->vkind[b]) != 1 ||
            o->vkind[a] == PX_R_F32 || o->vkind[b] == PX_R_F32)
            continue;
        /* (SEL d, x, y, P: P ? x : y; x the smaller where P says x < y) */
        smaller = (lt == 1) == (x == a);
        if (inv)
            smaller = !smaller;
        sprintf(sel->text, "VIMNMX.%s \1" "0, \1" "1, \1" "2, %s", u ? "U32" : "S32", smaller ? "PT" : "!PT");
        sel->nop = 3;
        n++;
    }
    /* the comparisons nothing reads now: gone */
    if (n) {
        memset(nrd, 0, ((size_t)o->nv + 1) * sizeof(int));
        for (i = 0; i < ni; i++) {
            if (o->i[i].guard >= 0)
                nrd[o->i[i].guard]++;
            for (j = 0; j < o->i[i].nop; j++)
                if (!o->i[i].op[j].def)
                    nrd[o->i[i].op[j].v]++;
        }
        for (i = 0; i < o->nv; i++)
            if (dpos[i] >= 0 && !nrd[i] && o->i[dpos[i]].nop == 3 && o->i[dpos[i]].op[0].v == i && o->i[dpos[i]].label < 0) {
                o->i[dpos[i]].text[0] = 0;
                o->i[dpos[i]].nop = 0;
                ngone++;
            }
        if (ngone) {
            for (i = 0, j = 0; i < ni; i++)
                if (o->i[i].text[0] || o->i[i].label >= 0)
                    { if (j != i) o->i[j] = o->i[i]; j++; }
            o->ni = j;
        }
    }
    if (getenv("PX_MINMAXLOG"))
        fprintf(stderr, "minmax: %d comparisons and choices are VIMNMX (%d comparisons gone)\n", n, ngone);
    free(dpos);
}

/* A load or store of shared memory by an address that is another register times four - "SHF.L.U32 a, x, 0x2"
   (through a copy, as an "add of the window's base" of 0 leaves) - addresses by x scaled: [x.X4], as ptxas has it
   (sm_8x; a pointer chase on the A4000 waited 43 clocks a step for ptxas's 23). x, the shift and the copy written
   once; the shift and the copy go when nothing else reads them (PX_NOLDSX4; PX_LDSX4LOG). */
static void cl_ldsx4(struct px_mfunc *o)
{
    int ni = o->ni, nv = o->nv, i, k, n = 0, ngone = 0, *nd, *di, *nrd;
    if (getenv("PX_NOLDSX4") || !SASS_SM8X || ni < 2)
        return;
    nd = (int *)calloc(((size_t)nv + 1) * 3, sizeof(int));
    di = nd + nv + 1, nrd = di + nv + 1;
    for (i = 0; i < ni; i++)
        for (k = 0; k < o->i[i].nop; k++)
            if (o->i[i].op[k].def)
                nd[o->i[i].op[k].v] += o->i[i].guard >= 0 || o->i[i].op[k].half || o->i[i].op[k].def != 1 ? 2 : 1, di[o->i[i].op[k].v] = i;
    for (i = 0; i < ni; i++) {
        struct px_minsn *mi = &o->i[i];
        char *b = !strncmp(mi->text, "LDS", 3) || !strncmp(mi->text, "STS", 3) ? strstr(mi->text, "[\1") : 0;
        int q, a, x;
        const struct px_minsn *d;
        if (!b || b[2] < '0' || b[2] >= '0' + mi->nop || (b[3] != ']' && b[3] != '+') || strncmp(mi->text + 3, ".U8", 3) == 0)
            continue;
        q = b[2] - '0';
        a = mi->op[q].v;
        if (mi->op[q].def || mi->op[q].half || nd[a] != 1)
            continue;
        d = &o->i[di[a]];
        if (d->nop == 2 && d->guard < 0 && !d->op[1].half && (!strcmp(d->text, "IADD \1" "0, \1" "1, RZ") || !strcmp(d->text, "MOV \1" "0, \1" "1")) && nd[d->op[1].v] == 1)
            d = &o->i[di[d->op[1].v]];
        if (d->nop != 2 || d->guard >= 0 || d->op[1].half || (strcmp(d->text, "SHF.L.U32 \1" "0, \1" "1, 0x2, RZ") && strcmp(d->text, "IMAD.SHL.U32 \1" "0, \1" "1, 0x4, RZ")))
            continue;
        x = d->op[1].v;
        if (nd[x] != 1 || o->vkind[x] == PX_R_PRED)
            continue;
        {
            char tail[PX_MTEXT];
            if (strlen(mi->text) + 4 >= PX_MTEXT)
                continue;
            strcpy(tail, b + 3);
            memcpy(b + 3, ".X4", 3);
            memcpy(b + 6, tail, strlen(tail) + 1);
        }
        mi->op[q].v = x;
        n++;
    }
    /* the shifts and copies nothing reads now: gone */
    if (n) {
        for (i = 0; i < ni; i++) {
            if (o->i[i].guard >= 0)
                nrd[o->i[i].guard]++;
            for (k = 0; k < o->i[i].nop; k++)
                if (!o->i[i].op[k].def)
                    nrd[o->i[i].op[k].v]++;
        }
        for (k = 0; k < 2; k++) /* (the copies first: then the shifts they read) */
            for (i = ni; i-- > 0;) {
                struct px_minsn *mi = &o->i[i];
                if (mi->nop == 2 && mi->guard < 0 && mi->label < 0 && mi->op[0].def == 1 && nd[mi->op[0].v] == 1 && !nrd[mi->op[0].v] &&
                    (!strcmp(mi->text, "IADD \1" "0, \1" "1, RZ") || !strcmp(mi->text, "MOV \1" "0, \1" "1") || !strcmp(mi->text, "SHF.L.U32 \1" "0, \1" "1, 0x2, RZ") ||
                     !strcmp(mi->text, "IMAD.SHL.U32 \1" "0, \1" "1, 0x4, RZ"))) {
                    nrd[mi->op[1].v]--;
                    mi->text[0] = 0;
                    mi->nop = 0;
                    ngone++;
                }
            }
        if (ngone) {
            for (i = 0, k = 0; i < ni; i++)
                if (o->i[i].text[0] || o->i[i].label >= 0)
                    { if (k != i) o->i[k] = o->i[i]; k++; }
            o->ni = k;
        }
    }
    if (getenv("PX_LDSX4LOG"))
        fprintf(stderr, "ldsx4: %d accesses of shared memory by a register scaled (%d instructions gone)\n", n, ngone);
    free(nd);
}

static void cl_selfold(struct px_mfunc *o)
{
    int ni = o->ni, nv = o->nv, i, j, k, q, n = 0, nb_ = 0, round, wayb = getenv("PX_SELFOLDB") ? atoi(getenv("PX_SELFOLDB")) : 1;
    int *nd, *nu, *labpos;
    unsigned char *touched;
    if (getenv("PX_NOSELFOLD") || ni < 2)
        return;
    nd = (int *)malloc(((size_t)nv + 1) * 2 * sizeof(int));
    nu = nd + nv + 1;
    labpos = (int *)malloc(((size_t)o->nlab + 1) * sizeof(int));
    touched = (unsigned char *)malloc((size_t)nv + 1);
    for (round = 0; round < 8; round++) {
        int *blk, w, did = 0, stale = 1;
        unsigned *lin = cl_livein(o, &blk, &w);
        memset(touched, 0, (size_t)nv + 1);
        for (i = 0; i < o->nlab; i++)
            labpos[i] = -1;
        for (i = 0; i < ni; i++)
            if (o->i[i].label >= 0 && o->i[i].label < o->nlab)
                labpos[o->i[i].label] = i;
        for (j = 1; j < ni; j++) {
            struct px_minsn *sel = &o->i[j];
            int inv, side, done = 0, wd = 1;
            const char *rest = !strncmp(sel->text, "SEL ", 4) ? sel->text + 4 : !strncmp(sel->text, "FSEL ", 5) ? sel->text + 5 : 0;
            if (!rest && !strncmp(sel->text, "SEL.64 ", 7))
                rest = sel->text + 7, wd = 2;
            if (!rest || strncmp(rest, "\1" "0, \1" "1, \1" "2, ", 12) || sel->nop != 4 || sel->guard >= 0 || sel->label >= 0 || !sel->op[0].def || sel->op[0].half)
                continue;
            if (!strcmp(rest + 12, "\1" "3"))
                inv = 0;
            else if (!strcmp(rest + 12, "!\1" "3"))
                inv = 1;
            else
                continue;
            if (o->vkind[sel->op[3].v] != PX_R_PRED)
                continue;
            /* (the counts of writes and reads: again only after a SEL was folded - counted for every SEL they were
               three quarters of the time px took for a kernel of ufsm's with many of them) */
            for (i = 0; i < ni && stale; i++) {
                if (!i)
                    memset(nd, 0, ((size_t)nv + 1) * 2 * sizeof(int));
                if (o->i[i].guard >= 0)
                    nu[o->i[i].guard]++;
                for (k = 0; k < o->i[i].nop; k++) {
                    if (o->i[i].op[k].def)
                        nd[o->i[i].op[k].v]++;
                    else
                        nu[o->i[i].op[k].v]++;
                }
            }
            stale = 0;
            for (side = 0; side < 2 && !done; side++) {
                int d = sel->op[0].v, t = sel->op[1 + side].v, a = sel->op[2 - side].v, P = sel->op[3].v, b0 = j, di = -1, da = 0, ua = 0, ok = 1, waya = 1;
                struct px_minsn m;
                if (getenv("PX_SELFOLDLOG") && atoi(getenv("PX_SELFOLDLOG")) > 2 && !round)
                    fprintf(stderr, "selfold: %d: side %d %.5s same %d writes of d %d of t %d reads of t %d kinds %d %d %d\n", j, side, sel->text, d == a || d == t || a == t, nd[d], nd[t], nu[t],
                            o->vkind[d], o->vkind[a], o->vkind[t]);
                if (sel->op[1].half || sel->op[2].half || d == a || d == t || a == t || nd[d] != 1 || nd[t] != 1 || nu[t] != 1)
                    continue;
                if (o->vkind[d] != o->vkind[a] || o->vkind[d] != o->vkind[t] || cl_width(o->vkind[d]) != wd || o->vkind[d] == PX_R_PRED)
                    continue;
                for (i = 0; i < o->npack && ok; i++) {
                    if (o->pack[i].g == d || o->pack[i].g == a || o->pack[i].g == t)
                        ok = 0;
                    for (k = 0; k < o->pack[i].n; k++)
                        if (o->pack[i].v[k] == d || o->pack[i].v[k] == a || o->pack[i].v[k] == t)
                            ok = 0;
                }
                if (!ok)
                    continue;
                /* the straight line back from the SEL */
                while (b0 > 0 && o->i[b0].label < 0 && o->i[b0 - 1].target < 0 && strcmp(o->i[b0 - 1].text, "EXIT") && strncmp(o->i[b0 - 1].text, "BPT", 3))
                    b0--;
                for (i = b0; i <= j; i++) {
                    const struct px_minsn *mi = &o->i[i];
                    for (k = 0; k < mi->nop; k++) {
                        if (mi->op[k].v == a) {
                            if (mi->op[k].def) {
                                /* (the first write of a: all of it, under no guard) */
                                if (!da && (mi->guard >= 0 || mi->op[k].def != 1 || mi->op[k].half || k != 0))
                                    waya = 0;
                                if (mi->op[k].half)
                                    waya = 0;
                                da++;
                            } else {
                                if (!da || mi->op[k].half)
                                    waya = 0;
                                ua++;
                            }
                        }
                        if (mi->op[k].v == t && mi->op[k].def)
                            di = i;
                    }
                }
                if (di < 0)
                    continue;
                if (da != nd[a] || ua != nu[a])
                    waya = 0;
                m = o->i[di];
                if (m.guard >= 0 || m.target >= 0 || m.op[0].v != t || m.op[0].def != 1 || m.op[0].half || m.nop > 5 || !cl_pure(&m) || !cl_conv(&m, -1) ||
                    (wd == 2 && !strstr(m.text, "64") && !strstr(m.text, "WIDE")))
                    continue;
                for (k = 1; k < m.nop && ok; k++) {
                    if (m.op[k].def || m.op[k].v == t)
                        ok = 0;
                    for (i = di + 1; i < j && ok; i++)
                        for (q = 0; q < o->i[i].nop; q++)
                            if (o->i[i].op[q].def && o->i[i].op[q].v == m.op[k].v)
                                ok = 0;
                }
                if (!ok)
                    continue;
                if (!waya) {
                    /* the second way: a is dead behind the SEL, d wherever a is written */
                    if (getenv("PX_SELFOLDLOG") && atoi(getenv("PX_SELFOLDLOG")) > 1 && !round)
                        fprintf(stderr, "selfold: %d: wd %d touched %d a alive behind %d (writes of a %d here %d, reads %d here %d)\n", j, wd, touched[a] || touched[d] || touched[t] || touched[P],
                                sf_live(o, lin, blk, w, labpos, j, a), nd[a], da, nu[a], ua);
                    if (!wayb || wd != 1 || touched[a] || touched[d] || touched[t] || touched[P] || sf_live(o, lin, blk, w, labpos, j, a))
                        continue;
                    for (k = 1; k < m.nop && ok; k++)
                        if (touched[m.op[k].v])
                            ok = 0;
                    for (i = 0; i < ni && ok; i++)
                        for (k = 0; k < o->i[i].nop && ok; k++)
                            if (i != j && o->i[i].op[k].def && o->i[i].op[k].v == a && sf_live(o, lin, blk, w, labpos, i, d))
                                ok = 0;
                    if (!ok)
                        continue;
                    nb_++;
                }
                touched[a] = touched[d] = touched[t] = touched[P] = 1;
                for (k = 1; k < m.nop; k++)
                    touched[m.op[k].v] = 1;
                m.op[0].v = a;
                m.guard = P;
                m.gneg = (unsigned char)((inv ^ side) != 0);
                m.label = -1;
                m.stmt = sel->stmt;
                o->i[di].text[0] = 0;
                o->i[di].nop = 0;
                o->i[di].guard = -1;
                *sel = m;
                stale = 1;
                for (i = 0; i < ni; i++)
                    for (k = 0; k < o->i[i].nop; k++)
                        if (o->i[i].op[k].v == d)
                            o->i[i].op[k].v = a;
                n++;
                done = did = 1;
            }
        }
        free(lin);
        free(blk);
        if (!did)
            break;
    }
    for (i = 0, j = 0; i < ni; i++)
        if (o->i[i].text[0] || o->i[i].label >= 0)
            { if (j != i) o->i[j] = o->i[i]; j++; }
    o->ni = j;
    if (getenv("PX_SELFOLDLOG"))
        fprintf(stderr, "selfold: %d SELs are their instruction under a guard (%d of them the second way)\n", n, nb_);
    free(nd);
    free(labpos);
    free(touched);
}

/* An address that is a number, or a register and a number, stands in the load or store itself: the front end
   writes "mov.u64 %rd, table; add.u64 %rd, %rd, 0x494; ld.const.f32 %f, [%rd]" for each of a table's values,
   and that was "MOV R, 0x0; MOV R+1, RZ; IADD.64 R, R, 0x494; LDC F, c[0x3][R]" where ptxas has
   "c[0x3][0x494]" - 727 loads from the bank in ufsm's head kernel, three quarters of its MOVs and adds. For
   LDC of bank 3 and LDS / STS (32 bits of address), along each straight line: what the lower half of a
   register is - a number (MOV), or a register as it stands plus a number (IADD, IADD.64 of a number, copies)
   - until it or that register is written again; the new form is asked of px_asm. The instructions that made
   the address go with cleanup's dead ones. PX_NOCADDR; PX_CADDRLOG. */
static void cl_addr(struct px_mfunc *o)
{
    int ni = o->ni, nv = o->nv, i, k, n = 0, epoch = 1, nocsm = getenv("PX_NOCADDRSM") != 0;
    int *se, *sroot, *sver, *ver, *fake, *keep = o->phys;
    unsigned long *soff;
    unsigned char *g64;
    if (getenv("PX_NOCADDR") || ni < 2)
        return;
    /* (of each register: se the stretch its state is of, sroot the register it is a number more than or -2
       for a number alone, sver that register's count of writes then, soff the number) */
    se = (int *)calloc(((size_t)nv + 1) * 5, sizeof(int));
    sroot = se + nv + 1, sver = sroot + nv + 1, ver = sver + nv + 1, fake = ver + nv + 1;
    soff = (unsigned long *)calloc((size_t)nv + 1, sizeof *soff);
    g64 = (unsigned char *)calloc((size_t)nv + 1, 1);
    for (i = 0; i < nv; i++)
        fake[i] = o->vkind[i] == PX_R_PRED ? i % 6 : 8 + 4 * (i % 58);
#define AD_OK(v_) (se[v_] == epoch && (sroot[v_] == -2 || sver[v_] == ver[sroot[v_]]))
    for (i = 0; i < ni; i++) {
        struct px_minsn *mi = &o->i[i];
        char *br = strstr(mi->text, "[\1");
        int ldc = !strncmp(mi->text, "LDC", 3) && strstr(mi->text, "c[0x3][\1") != 0, glb;
        if (mi->label >= 0)
            epoch++;
        /* (and the shared-memory place of LDGSTS, its first operand: ultra's weight-gradient kernel added 0x200
           to 0xe00 and 0x1000 to 0x1180 to a base for each of its 30 copies, where ptxas has [R+0x200] ...;
           PX_NOCADDRGS) */
        /* (and the 64-bit address of LDG / STG, a register written by IADD.64 of a number or copied: the front
           end writes "add.s64 %rd116, %rd115, 55296" for each of the four weight fragments of nwc's conv
           forward kernel and its 27 taps, 192 IADD.64 where ptxas has [R+0xd800]. PX_NOCADDRG) */
        glb = br && (!strncmp(mi->text, "LDG.", 4) || !strncmp(mi->text, "STG.", 4)) && !strncmp(br + 3, ".64", 3) && !getenv("PX_NOCADDRG");
        /* (and REDG / ATOMG's: nwc's attention backward adds its dq rows with "add.s64 %rd, %rd, 32; red.global.add.u64
           [%rd]", 28 of them a tile each an IADD.64 that the reduction waited 12 cycles for, where ptxas has
           [R20.64+0xc0]. PX_NOCADDRR) */
        glb |= br && (!strncmp(mi->text, "REDG.", 5) || !strncmp(mi->text, "ATOMG.", 6)) && !strncmp(br + 3, ".64", 3) && !getenv("PX_NOCADDRR");
        /* (and LDSM's: nwc's attention backward kernel added 0x7000, 0x7700, ... to one base for each matrix load,
           179 million IADD more than ptxas's [R+0x7000] in a winding train step's 36 launches. PX_NOCADDRSM) */
        if (br && (ldc || glb || !strncmp(mi->text, "LDS", 3) || !strncmp(mi->text, "STS", 3) || (!strncmp(mi->text, "LDGSTS", 6) && !getenv("PX_NOCADDRGS"))) &&
            (strncmp(mi->text, "LDSM", 4) || !nocsm)) {
            char *end = br + 3 + (glb ? 3 : 0), line[PX_MTEXT + 80], tail[PX_MTEXT], nt[2 * PX_MTEXT + 64];
            const char *er;
            struct sass_insn si;
            struct px_minsn m2;
            unsigned long off, off0 = 0;
            int pos = (int)(br - mi->text) + 1, a, good = 1;
            k = br[2] - '0';
            if (k < 0 || k >= mi->nop || mi->op[k].def || mi->op[k].half)
                good = 0;
            if (good && *end == '+') {
                if (end[1] != '0' || end[2] != 'x')
                    good = 0;
                else
                    off0 = strtoul(end + 1, &end, 16);
            }
            if (good && *end != ']')
                good = 0;
            a = good ? mi->op[k].v : -1;
            if (good && glb && (!g64[a] || sroot[a] < 0))
                good = 0;
            if (good && AD_OK(a) && !(sroot[a] == -2 && (!ldc || k != mi->nop - 1))) {
                off = (soff[a] + off0) & 0xffffffffUL;
                if (off < (glb ? 0x800000UL : 0x1000000UL)) {
                    m2 = *mi;
                    strcpy(tail, end);
                    memcpy(nt, mi->text, (size_t)pos);
                    if (sroot[a] == -2)
                        sprintf(nt + pos, "0x%lx", off);
                    else if (off)
                        sprintf(nt + pos, "\1%d+0x%lx", k, off);
                    else
                        sprintf(nt + pos, "\1%d", k);
                    strcat(nt, tail);
                    if (glb) {
                        /* (the register and its ".64" stay where they were in the text) */
                        memcpy(nt, mi->text, (size_t)pos);
                        sprintf(nt + pos, off ? "\1%d.64+0x%lx" : "\1%d.64", k, off);
                        strcat(nt, tail);
                    }
                    if (strlen(nt) < PX_MTEXT - 1) {
                        strcpy(m2.text, nt);
                        if (sroot[a] == -2)
                            m2.nop--;
                        else
                            m2.op[k].v = sroot[a];
                        o->phys = fake;
                        px_mprint_phys(o, &m2, line);
                        o->phys = keep;
                        if (px_asm(line, 0, &si, &er)) {
                            *mi = m2;
                            n++;
                        }
                    }
                }
            }
        }
        /* what this instruction makes known, and what it ends */
        {
            int d = mi->nop >= 1 && mi->op[0].def && !mi->op[0].half ? mi->op[0].v : -1, nroot = -1, src, ng64 = 0;
            unsigned long noff = 0;
            if (d >= 0 && mi->guard < 0 && mi->op[0].def != 3 && o->vkind[d] != PX_R_PRED) {
                if (mi->nop == 1 && !strncmp(mi->text, "MOV \1" "0, 0x", 10) && !strchr(mi->text + 10, ' ')) {
                    nroot = -2;
                    noff = strtoul(mi->text + 8, 0, 16) & 0xffffffffUL;
                } else if (mi->nop == 1 && !strcmp(mi->text, "MOV \1" "0, RZ"))
                    nroot = -2;
                else if (mi->nop == 2 && !mi->op[1].def && !mi->op[1].half && o->vkind[mi->op[1].v] != PX_R_PRED) {
                    const char *q = strstr(mi->text, ", 0x");
                    int add = (!strncmp(mi->text, "IADD.64 \1" "0, \1" "1, 0x", 18) || !strncmp(mi->text, "IADD \1" "0, \1" "1, 0x", 15)) && q &&
                              !strchr(q + 2, ' ') && !strchr(q + 2, ',');
                    int cpy = !strcmp(mi->text, "MOV.64 \1" "0, \1" "1") || !strcmp(mi->text, "MOV \1" "0, \1" "1");
                    src = mi->op[1].v;
                    if (add || cpy) {
                        unsigned long kk = add ? strtoul(q + 2, 0, 16) : 0;
                        /* (a 64-bit add of a small number, or a 64-bit copy, of a register that is a 64-bit
                           value as it stands or such again: the whole 64 bits are register + number) */
                        ng64 = o->vkind[d] == PX_R_B64 && o->vkind[src] == PX_R_B64 && (cpy ? mi->text[3] == '.' : mi->text[4] == '.') &&
                               kk < 0x800000UL && (!AD_OK(src) || g64[src]);
                        if (AD_OK(src)) {
                            nroot = sroot[src];
                            noff = (soff[src] + kk) & 0xffffffffUL;
                            if (nroot >= 0)
                                sver[d] = sver[src];
                        } else if (src != d) {
                            nroot = src;
                            noff = kk & 0xffffffffUL;
                            sver[d] = ver[src];
                        }
                    }
                }
            }
            /* (every register this writes any part of the lower half of: what leaned on it is gone) */
            for (k = 0; k < mi->nop; k++)
                if (mi->op[k].def && (!mi->op[k].half || o->vkind[mi->op[k].v] == PX_R_B64)) { /* (the upper half too: a 64-bit address) */
                    ver[mi->op[k].v]++;
                    se[mi->op[k].v] = 0;
                }
            if (nroot != -1 && !(nroot >= 0 && nroot == d)) {
                g64[d] = (unsigned char)ng64;
                se[d] = epoch;
                sroot[d] = nroot;
                soff[d] = noff;
                if (nroot >= 0 && sver[d] != ver[nroot])
                    se[d] = 0;
            }
        }
        if (mi->target >= 0 || !strcmp(mi->text, "EXIT"))
            epoch++;
    }
#undef AD_OK
    /* What made those addresses and is read by nothing else now: a register all of whose writers only
       compute, and whose every reader is one of those writers (the add that reads what the MOV wrote), goes
       with all of them - cleanup's own step does not see through a 64-bit register written by halves. */
    if (n) {
        unsigned char *cand = (unsigned char *)calloc((size_t)nv + 1, 3), *bad = cand + nv + 1, *any = bad + nv + 1;
        int ch, ngone = 0;
        for (i = 0; i < ni; i++) /* (candidates: what a MOV of a number or an add of a number writes) */
            if (o->i[i].nop >= 1 && o->i[i].op[0].def && (!strncmp(o->i[i].text, "MOV \1" "0, 0x", 10) || !strncmp(o->i[i].text, "IADD", 4)))
                cand[o->i[i].op[0].v] = 1;
        for (i = 0; i < o->npack; i++) {
            cand[o->pack[i].g] = 0;
            for (k = 0; k < o->pack[i].n; k++)
                cand[o->pack[i].v[k]] = 0;
        }
        do {
            ch = 0;
            memset(bad, 0, (size_t)nv + 1);
            memset(any, 0, (size_t)nv + 1);
            for (i = 0; i < ni; i++) {
                const struct px_minsn *mi = &o->i[i];
                int d = mi->nop >= 1 && mi->op[0].def ? mi->op[0].v : -1;
                int simple = d >= 0 && mi->guard < 0 && mi->target < 0 && mi->label < 0 && cl_pure(mi) && (!strncmp(mi->text, "MOV", 3) || !strncmp(mi->text, "IADD", 4));
                if (mi->guard >= 0)
                    bad[mi->guard] = 1;
                for (k = 0; k < mi->nop; k++) {
                    int v = mi->op[k].v;
                    if (mi->op[k].def) {
                        any[v] = 1;
                        if (!simple || k != 0)
                            bad[v] = 1;
                    } else if (!simple || v != d)
                        bad[v] = 1;
                }
            }
            for (i = 0; i < ni; i++) {
                struct px_minsn *mi = &o->i[i];
                int d = mi->nop >= 1 && mi->op[0].def ? mi->op[0].v : -1;
                if (d < 0 || !cand[d] || bad[d] || !any[d] || !mi->text[0])
                    continue;
                mi->text[0] = 0;
                mi->nop = 0;
                ngone++;
                ch = 1;
            }
        } while (ch);
        for (i = 0, k = 0; i < ni; i++)
            if (o->i[i].text[0] || o->i[i].label >= 0)
                { if (k != i) o->i[k] = o->i[i]; k++; }
        o->ni = k;
        free(cand);
        if (getenv("PX_CADDRLOG"))
            fprintf(stderr, "caddr: %d loads and stores have their address's number, %d instructions go\n", n, ngone);
    }
    free(se);
    free(soff);
    free(g64);
}

/* Four 32-bit loads from shared memory at 16n, 16n + 4, 16n + 8, 16n + 12 of the block's window are one
   LDS.128 into four registers that follow each other, as ptxas has them (88 of them in ufsm's fused head
   backward kernel, for 464 loads): in one straight line, with nothing between the first and the last of
   the four that writes memory or is not a plain instruction or a load, the base register being the
   window's own (S2R SR_CgaCtaId shifted by 24: its low bits are nothing) and not written between. The wide
   load stands where the first of the four stood; each of the four becomes a copy from its member, which
   cleanup's copies then read directly. Not when selecting again after the registers did not suffice (four
   registers in a row are harder to find). PX_NOLDSVEC; PX_LDSVECLOG. */
static void cl_ldsvec(struct px_mfunc *o)
{
    int ni = o->ni, nv0 = o->nv, i, j, k, n = 0, ng = 0;
    int *ndef, *ldef;
    struct px_minsn *out;
    unsigned char *first, *memb;
    int *grp;
    if (getenv("PX_NOLDSVEC") || px_isel_safe || ni < 4)
        return;
    ndef = (int *)calloc(((size_t)nv0 + 1) * 2 + (size_t)ni + 1, sizeof(int));
    ldef = ndef + nv0 + 1, grp = ldef + nv0 + 1;
    first = (unsigned char *)calloc((size_t)ni + 1, 2), memb = first + ni + 1;
    for (i = 0; i < ni; i++)
        for (k = 0; k < o->i[i].nop; k++)
            if (o->i[i].op[k].def) {
                ndef[o->i[i].op[k].v]++;
                ldef[o->i[i].op[k].v] = i;
            }
    o->vkind = (unsigned char *)realloc(o->vkind, (size_t)nv0 + (size_t)ni / 4 + 2);
#define LV_IS(mi_) ((mi_)->nop == 2 && (mi_)->guard < 0 && !strncmp((mi_)->text, "LDS \1" "0, [\1" "1+0x", 14) && (mi_)->op[0].def == 1 && !(mi_)->op[0].half && \
                    !(mi_)->op[1].half && cl_width(o->vkind[(mi_)->op[0].v]) == 1 && o->vkind[(mi_)->op[0].v] != PX_R_PRED)
    for (i = 0; i < ni; i++) {
        const struct px_minsn *mi = &o->i[i];
        unsigned long o0;
        int base, at[4], got = 1, lastj = i, ok = 1;
        char *e;
        if (memb[i] || !LV_IS(mi))
            continue;
        o0 = strtoul(mi->text + 12, &e, 16);
        base = mi->op[1].v;
        if (getenv("PX_LDSVECLOG") && atoi(getenv("PX_LDSVECLOG")) > 1 && i < 4000 && ng < 2)
            fprintf(stderr, "ldsvec: %s off %lx rest '%s' base written %d times by: %s\n", mi->text, o0, e, ndef[base], o->i[ldef[base]].text);
        /* (the window's base: S2R SR_CgaCtaId and the shift, in one register) */
        if (strcmp(e, "]") || (o0 & 15) || ndef[base] != 2 || ldef[base] < 1 || strcmp(o->i[ldef[base]].text, "SHF.L.U32 \1" "0, \1" "1, 0x18, RZ") ||
            o->i[ldef[base]].op[1].v != base || strncmp(o->i[ldef[base] - 1].text, "S2R \1" "0, SR_CgaCtaId", 20) || o->i[ldef[base] - 1].op[0].v != base)
            continue;
        at[0] = i, at[1] = at[2] = at[3] = -1;
        for (j = i + 1; j < ni && j - i <= 40 && got < 4; j++) {
            const struct px_minsn *mj = &o->i[j];
            if (mj->label >= 0 || mj->target >= 0 || !mj->text[0] || !cl_rokind(mj) || !strncmp(mj->text, "ST", 2))
                break;
            if (!memb[j] && LV_IS(mj) && mj->op[1].v == base) {
                unsigned long oj = strtoul(mj->text + 12, &e, 16);
                if (!strcmp(e, "]") && oj > o0 && oj < o0 + 16 && !(oj & 3) && at[(oj - o0) / 4] < 0) {
                    at[(oj - o0) / 4] = j;
                    got++;
                    lastj = j;
                }
            }
        }
        if (got < 4)
            continue;
        /* (the four write four different registers, and none of them is the base) */
        for (j = 0; j < 4 && ok; j++)
            for (k = 0; k < 4; k++)
                if ((j != k && o->i[at[j]].op[0].v == o->i[at[k]].op[0].v) || o->i[at[j]].op[0].v == base)
                    ok = 0;
        if (!ok)
            continue;
        (void)lastj;
        o->vkind[o->nv] = PX_R_B128;
        first[i] = 1;
        for (j = 0; j < 4; j++) {
            memb[at[j]] = (unsigned char)(j + 1);
            grp[at[j]] = o->nv;
        }
        o->nv++;
        ng++;
    }
#undef LV_IS
    if (ng) {
        out = (struct px_minsn *)malloc(((size_t)ni + (size_t)ng + 1) * sizeof *out);
        for (i = 0; i < ni; i++) {
            struct px_minsn m = o->i[i];
            if (first[i]) {
                struct px_minsn w = m;
                size_t ln = strlen(w.text);
                if (ln + 5 < PX_MTEXT) { /* ("LDS" and what follows it, ".128" between) */
                    memmove(w.text + 7, w.text + 3, ln - 3 + 1);
                    memcpy(w.text + 3, ".128", 4);
                }
                w.op[0].v = grp[i];
                w.op[0].def = 1;
                w.op[0].half = 0;
                out[n++] = w;
                m.label = -1;
            }
            if (memb[i]) {
                strcpy(m.text, "MOV \1" "0, \1" "1");
                m.op[1].v = grp[i];
                m.op[1].def = 0;
                m.op[1].half = (unsigned char)(memb[i] - 1);
                m.nop = 2;
            }
            out[n++] = m;
        }
        free(o->i);
        o->i = out;
        o->ni = n;
    }
    if (getenv("PX_LDSVECLOG"))
        fprintf(stderr, "ldsvec: %d loads of four\n", ng);
    free(ndef);
    free(first);
}

/* A store to the frame that the same store - the same place by the same register, the same width - follows in
   one straight line, with no load from the frame or through a pointer between and that register not written,
   is not done: only the last of them is ever read (the front end has "ld.local a; fma; st.local a; fma;
   st.local a; ..." for a local array that sums - ufsm's kron kernel: 256 stores for 16). Anything that
   names memory other than global, shared, constant or the frame's own stores ends the look. PX_NODSE;
   PX_DSELOG. */
static int dse_place(const struct px_minsn *mi, int *base, long *off, int *w)
{
    const char *t = mi->text + 3, *b = strchr(mi->text, '[');
    char *e;
    if (!b)
        return 0;
    if (*t == ' ')
        *w = 4;
    else if (!strncmp(t, ".64 ", 4))
        *w = 8;
    else if (!strncmp(t, ".U8 ", 4) || !strncmp(t, ".S8 ", 4))
        *w = 1;
    else if (!strncmp(t, ".U16 ", 5) || !strncmp(t, ".S16 ", 5))
        *w = 2;
    else if (!strncmp(t, ".128 ", 5))
        *w = 16;
    else
        return 0;
    b++;
    if (b[0] == 1 && b[1] >= '0' && b[1] < '0' + mi->nop)
        *base = mi->op[b[1] - '0'].v;
    else if (b[0] == 'R' && b[1] == '1')
        *base = -1;
    else
        return 0;
    b += 2;
    *off = 0;
    if (*b == ']')
        return 1;
    if ((b[0] != '+' && b[0] != '-') || b[1] != '0' || b[2] != 'x')
        return 0;
    *off = strtol(b + 3, &e, 16);
    if (b[0] == '-')
        *off = -*off;
    return *e == ']';
}

static void cl_dse(struct px_mfunc *o)
{
    int ni = o->ni, i, k, q, n = 0, np = 0;
    int pend[64];
    if (getenv("PX_NODSE"))
        return;
    for (i = 0; i < ni; i++) {
        struct px_minsn *mi = &o->i[i];
        const char *t = mi->text;
        int stl = !strncmp(t, "STL", 3), lb, lw;
        long lo;
        /* (a load from the frame at another place by the same register leaves a store waiting) */
        if (!strncmp(t, "LDL", 3) && mi->label < 0 && mi->target < 0 && dse_place(mi, &lb, &lo, &lw)) {
            for (k = 0; k < np; k++) {
                int eb, ew;
                long eo;
                if (!dse_place(&o->i[pend[k]], &eb, &eo, &ew) || eb != lb || (eo < lo + lw && lo < eo + ew))
                    pend[k--] = pend[--np];
            }
        } else if (mi->label >= 0 || mi->target >= 0 || !strncmp(t, "BRA", 3) || strstr(t, "CALL") || !strncmp(t, "RET", 3) || !strncmp(t, "EXIT", 4) ||
            (strchr(t, '[') && !stl && strncmp(t, "LDS", 3) && strncmp(t, "STS", 3) && strncmp(t, "LDG", 3) && strncmp(t, "STG", 3) && strncmp(t, "LDC", 3)))
            np = 0;
        if (stl && mi->nop >= 1 && mi->nop <= 2) {
            int base = mi->nop == 2 ? mi->op[0].v : -1;
            if (mi->guard < 0)
                for (k = 0; k < np; k++) {
                    struct px_minsn *e = &o->i[pend[k]];
                    if (!strcmp(e->text, t) && e->nop == mi->nop && (e->nop == 2 ? e->op[0].v : -1) == base) {
                        e->text[0] = 0;
                        e->nop = 0;
                        e->guard = -1;
                        pend[k--] = pend[--np];
                        n++;
                    }
                }
            if (np < 64)
                pend[np++] = i;
            continue;
        }
        for (q = 0; q < mi->nop; q++)
            if (mi->op[q].def)
                for (k = 0; k < np; k++)
                    if (o->i[pend[k]].nop == 2 && o->i[pend[k]].op[0].v == mi->op[q].v)
                        pend[k--] = pend[--np];
    }
    if (n) {
        for (i = 0, k = 0; i < ni; i++)
            if (o->i[i].text[0] || o->i[i].label >= 0)
                { if (k != i) o->i[k] = o->i[i]; k++; }
        o->ni = k;
    }
    if (getenv("PX_DSELOG"))
        fprintf(stderr, "dse: %d frame stores are not done\n", n);
}

/* A load from the frame that a store to the same place - by the same register, of the same width, unguarded - stands
   in front of in one straight line, with no other store that may be that place, nothing else that names memory other
   than global, shared or constant, and neither register written between, is a copy of what was stored. An inlined
   call passes its arguments and its result through the frame ("st.param; call; ld.param"): the e4m3 encode of nwc's
   fp8 output tiles, 88 of them, stored and loaded each argument (PX_NOSTLFWD; PX_STLFWDLOG). */
static int fw_reg(int kind)
{
    return kind == PX_R_B64 || kind == PX_R_F64 ? 8 : kind == PX_R_PRED || kind == PX_R_B128 || kind == PX_R_OTHER ? 0 : 4;
}

/* Each place of the frame that is only ever stored and loaded whole - by R1, at one offset, 32 or 64 bits, no other
   access overlapping it, nothing in the function naming the frame any other way - is a register: STL becomes a MOV
   into it (under the store's guard), LDL a MOV out of it, and cl_web then makes each of its values one of its own.
   An inlined call passes its arguments and its result through such places: nwc's fp8 output-tile encodes, 88 of them,
   stored and reloaded each (PX_NOFRAME2REG; PX_STLFWDLOG). */
static int f2r_r1(const char *t)
{
    const char *p;
    for (p = t; (p = strstr(p, "R1")) != 0; p += 2)
        if ((p == t || (p[-1] != 'U' && p[-1] != '[' && p[-1] != 'S')) && !(p[2] >= '0' && p[2] <= '9'))
            return 1; /* (R1 itself, not in an address of the frame: the frame's address is taken) */
    return 0;
}

static void cl_frame2reg(struct px_mfunc *o)
{
    int ni = o->ni, i, k, k2, ns = 0, cap = 64, bad = 0, nmade = 0, nacc = 0;
    long *so;
    int *sw, *sv, *sok;
    if (getenv("PX_NOFRAME2REG") || px_isel_safe || ni < 2)
        return;
    so = (long *)malloc((size_t)cap * sizeof(long));
    sw = (int *)malloc((size_t)cap * 3 * sizeof(int));
    sv = sw + cap, sok = sv + cap;
    for (i = 0; i < ni && !bad; i++) {
        const struct px_minsn *mi = &o->i[i];
        const char *t = mi->text;
        int isl = !strncmp(t, "LDL", 3), iss = !strncmp(t, "STL", 3), lb, lw, ok;
        long lo;
        if (strstr(t, "CALL") || strchr(t, '%') || f2r_r1(t) || (!isl && !iss && strstr(t, "[R1")) ||
            (strncmp(t, "LDL", 3) && strncmp(t, "STL", 3) && (strstr(t, "LDL") || strstr(t, "STL") || !strncmp(t, "LDLK", 4))))
            bad = 1;
        if (bad || (!isl && !iss))
            continue;
        if (!dse_place(mi, &lb, &lo, &lw) || lb >= 0) {
            bad = 1;
            continue;
        }
        ok = lw == 4 || lw == 8;
        if (isl)
            ok = ok && mi->nop == 1 && mi->op[0].def == 1 && !mi->op[0].half && fw_reg(o->vkind[mi->op[0].v]) == lw;
        else {
            const char *c = strstr(t, "], \1");
            ok = ok && mi->nop == 1 && c && c[4] == '0' && !mi->op[0].def && !mi->op[0].half && fw_reg(o->vkind[mi->op[0].v]) == lw;
        }
        for (k = 0; k < ns; k++)
            if (so[k] < lo + lw && lo < so[k] + sw[k])
                break;
        if (k < ns) {
            if (so[k] != lo || sw[k] != lw || !ok)
                sok[k] = 0;
            /* (one overlapping two: neither) */
            for (k2 = k + 1; k2 < ns; k2++)
                if (so[k2] < lo + lw && lo < so[k2] + sw[k2])
                    sok[k] = sok[k2] = 0;
            continue;
        }
        if (ns == cap) {
            int *nw = (int *)malloc((size_t)cap * 6 * sizeof(int));
            memcpy(nw, sw, (size_t)cap * sizeof(int)), memcpy(nw + 2 * cap, sv, (size_t)cap * sizeof(int)), memcpy(nw + 4 * cap, sok, (size_t)cap * sizeof(int));
            free(sw);
            sw = nw, sv = nw + 2 * cap, sok = nw + 4 * cap;
            cap *= 2;
            so = (long *)realloc(so, (size_t)cap * sizeof(long));
        }
        so[ns] = lo, sw[ns] = lw, sv[ns] = -1, sok[ns] = ok, ns++;
    }
    if (!bad) {
        for (k = 0; k < ns; k++)
            if (sok[k])
                nmade++;
        o->vkind = (unsigned char *)realloc(o->vkind, (size_t)(o->nv + nmade + 8));
        for (k = 0; k < ns; k++)
            if (sok[k]) {
                sv[k] = o->nv;
                o->vkind[o->nv++] = sw[k] == 8 ? PX_R_B64 : PX_R_B32;
            }
        for (i = 0; i < ni; i++) {
            struct px_minsn *mi = &o->i[i];
            int isl = !strncmp(mi->text, "LDL", 3), lb, lw;
            long lo;
            if ((!isl && strncmp(mi->text, "STL", 3)) || !dse_place(mi, &lb, &lo, &lw))
                continue;
            for (k = 0; k < ns && !(so[k] == lo && sw[k] == lw); k++)
                ;
            if (k == ns || !sok[k])
                continue;
            sprintf(mi->text, lw == 8 ? "MOV.64 \1" "0, \1" "1" : "MOV \1" "0, \1" "1");
            mi->nop = 2;
            if (isl) {
                mi->op[1].v = sv[k], mi->op[1].def = 0, mi->op[1].half = 0;
            } else {
                mi->op[1] = mi->op[0];
                mi->op[1].def = 0;
                mi->op[0].v = sv[k], mi->op[0].def = 1, mi->op[0].half = 0;
            }
            nacc++;
        }
    }
    if (getenv("PX_STLFWDLOG"))
        fprintf(stderr, "frame2reg: %d places of the frame of %d are registers (%d accesses)%s\n", nmade, ns, nacc, bad ? "; the frame is named otherwise" : "");
    free(so), free(sw);
}

static void cl_stlfwd(struct px_mfunc *o)
{
    int ni = o->ni, i, k, k2, q, n = 0, nsel = 0, np = 0;
    int pi[64], pb[64], pw[64], pv[64], pg[64], ps[64];
    long po[64];
#define FW_DROP(k_) (pi[k_] = pi[np - 1], pb[k_] = pb[np - 1], po[k_] = po[np - 1], pw[k_] = pw[np - 1], pv[k_] = pv[np - 1], \
                     pg[k_] = pg[np - 1], ps[k_] = ps[np - 1], np--)
    if (getenv("PX_NOSTLFWD") || px_isel_safe)
        return;
    for (i = 0; i < ni; i++) {
        struct px_minsn *mi = &o->i[i];
        const char *t = mi->text;
        int stl = !strncmp(t, "STL", 3), ldl = !strncmp(t, "LDL", 3), lb, lw;
        long lo;
        if (mi->label >= 0)
            np = 0;
        if (ldl && mi->guard < 0 && mi->nop >= 1 && mi->nop <= 2 && mi->op[0].def == 1 && !mi->op[0].half && dse_place(mi, &lb, &lo, &lw)) {
            /* the latest store of the place; if it is under a guard, the one before it of the place, unguarded or
               under the other sense of that guard: the load is the one or the other */
            for (k = -1, q = 0; q < np; q++)
                if (pb[q] == lb && po[q] == lo && pw[q] == lw && (k < 0 || pi[q] > pi[k]))
                    k = q;
            k2 = -1;
            if (k >= 0 && pg[k] >= 0 && !getenv("PX_NOSTLFWDSEL"))
                for (q = 0; q < np; q++)
                    if (q != k && pb[q] == lb && po[q] == lo && pw[q] == lw && (pg[q] < 0 || (pg[q] == pg[k] && ps[q] != ps[k])))
                        k2 = q;
            if (k >= 0 && (pg[k] < 0 || k2 >= 0) && fw_reg(o->vkind[mi->op[0].v]) == lw && fw_reg(o->vkind[pv[k]]) == lw &&
                (k2 < 0 || fw_reg(o->vkind[pv[k2]]) == lw)) {
                struct px_mop d = mi->op[0], v = {0}, v2 = {0}, g = {0};
                v.v = pv[k];
                v2.v = k2 >= 0 ? pv[k2] : -1;
                if (k2 < 0) {
                    sprintf(mi->text, lw == 8 ? "MOV.64 \1" "0, \1" "1" : "MOV \1" "0, \1" "1");
                    mi->nop = 2;
                } else {
                    /* (SEL d, a, b, p: p ? a : b; the latest store is under p, or under !p) */
                    sprintf(mi->text, lw == 8 ? "SEL.64 \1" "0, \1" "1, \1" "2, \1" "3" : "SEL \1" "0, \1" "1, \1" "2, \1" "3");
                    g.v = pg[k];
                    mi->nop = 4;
                    if (ps[k])
                        v = v2, v2.v = pv[k];
                    nsel++;
                }
                mi->op[0] = d;
                mi->op[1] = v;
                if (k2 >= 0)
                    mi->op[2] = v2, mi->op[3] = g;
                n++;
            }
        } else if (stl) {
            const char *c = strstr(t, "], \1");
            int sv = c && c[4] >= '0' && c[4] < '0' + mi->nop ? mi->op[c[4] - '0'].v : -1, half = sv >= 0 && mi->op[c[4] - '0'].half, keep = -1;
            if (!dse_place(mi, &lb, &lo, &lw))
                np = 0;
            else {
                /* (under a guard: the latest store of this very place stays, if it is unguarded or under the other
                   sense of the same guard - the place is the one or the other after) */
                if (mi->guard >= 0)
                    for (k = 0; k < np; k++)
                        if (pb[k] == lb && po[k] == lo && pw[k] == lw && (keep < 0 || pi[k] > pi[keep]))
                            keep = k;
                if (keep >= 0 && !(pg[keep] < 0 || (pg[keep] == mi->guard && ps[keep] != mi->gneg)))
                    keep = -1;
                if (keep >= 0)
                    keep = pi[keep];
                for (k = 0; k < np; k++)
                    if ((pb[k] != lb || (po[k] < lo + lw && lo < po[k] + pw[k])) && pi[k] != keep)
                        FW_DROP(k), k--;
            }
            if (sv >= 0 && !half && (lw == 4 || lw == 8) && np < 64 && dse_place(mi, &lb, &lo, &lw))
                pi[np] = i, pb[np] = lb, po[np] = lo, pw[np] = lw, pv[np] = sv, pg[np] = mi->guard, ps[np] = mi->gneg, np++;
            else if (mi->guard >= 0 && dse_place(mi, &lb, &lo, &lw))
                for (k = 0; k < np; k++) /* (one under a guard that is not kept: what was there may or may not be) */
                    if (pb[k] == lb && po[k] < lo + lw && lo < po[k] + pw[k])
                        FW_DROP(k), k--;
            continue;
        } else if (mi->target >= 0 || !strncmp(t, "BRA", 3) || strstr(t, "CALL") || !strncmp(t, "RET", 3) || !strncmp(t, "EXIT", 4) ||
                   (strchr(t, '[') && !ldl && strncmp(t, "LDS", 3) && strncmp(t, "STS", 3) && strncmp(t, "LDG", 3) && strncmp(t, "STG", 3) &&
                    strncmp(t, "LDC", 3)))
            np = 0;
        /* (a register written: what it stored, the address it named or the guard it was under is not that any more) */
        for (q = 0; q < mi->nop; q++)
            if (mi->op[q].def)
                for (k = 0; k < np; k++)
                    if (pv[k] == mi->op[q].v || pb[k] == mi->op[q].v || pg[k] == mi->op[q].v)
                        FW_DROP(k), k--;
    }
#undef FW_DROP
    /* the stores to places of the frame (by R1) that no load reads, when every load is by R1 and nothing else names
       the frame: not done */
    if (n) {
        int nr = 0, cap = 64, other = 0, nst = 0;
        long *ro = (long *)malloc((size_t)cap * sizeof(long));
        int *rw = (int *)malloc((size_t)cap * sizeof(int));
        for (i = 0; i < ni && !other; i++) {
            const char *t = o->i[i].text;
            int lb, lw;
            long lo;
            if (!strncmp(t, "LDL", 3) || (strchr(t, '[') && strstr(t, "R1") && strncmp(t, "STL", 3)) || strstr(t, "CALL") || strchr(t, '%')) {
                if (strncmp(t, "LDL", 3) || !dse_place(&o->i[i], &lb, &lo, &lw) || lb >= 0) {
                    other = 1;
                    break;
                }
                if (nr == cap)
                    cap *= 2, ro = (long *)realloc(ro, (size_t)cap * sizeof(long)), rw = (int *)realloc(rw, (size_t)cap * sizeof(int));
                ro[nr] = lo, rw[nr++] = lw;
            } else if (!strncmp(t, "STL", 3) && (!dse_place(&o->i[i], &lb, &lo, &lw) || lb >= 0))
                other = 1;
        }
        for (i = 0; i < ni && !other; i++) {
            struct px_minsn *mi = &o->i[i];
            int lb, lw;
            long lo;
            if (strncmp(mi->text, "STL", 3) || mi->label >= 0 || !dse_place(mi, &lb, &lo, &lw))
                continue;
            for (k = 0; k < nr && !(ro[k] < lo + lw && lo < ro[k] + rw[k]); k++)
                ;
            if (k == nr) {
                mi->text[0] = 0;
                mi->nop = 0;
                mi->guard = -1;
                nst++;
            }
        }
        if (nst) {
            for (i = 0, k = 0; i < ni; i++)
                if (o->i[i].text[0] || o->i[i].label >= 0)
                    { if (k != i) o->i[k] = o->i[i]; k++; }
            o->ni = k;
        }
        if (getenv("PX_STLFWDLOG"))
            fprintf(stderr, "stlfwd: %d stores to the frame that nothing reads are not done\n", nst);
        free(ro), free(rw);
    }
    if (getenv("PX_STLFWDLOG"))
        fprintf(stderr, "stlfwd: %d loads from the frame are copies of what was stored (%d of them a choice of two)\n", n, nsel);
}

/* A load from the frame that the same load - the same place by the same register, the same width - stands in
   front of on every way to it, with no store to the frame that may be that place nor anything else that names
   memory other than global, shared or constant since, both registers written once in the kernel, is a copy
   of what the first one read (PTX reads an element of a local array wherever it is used:
   ufsm's fp4 wgrad kernel has 24 loads in its inner loop where ptxas has 8, and a load from the frame is
   waited for). PX_NOLDLCSE; PX_LDLCSELOG. */
/* (the register an address in the frame is made of: PTX has "cvta.to.local.u64 b, a" in front of every load,
   "IADD.64 b, a, -w" with w the window's base from the bank - a, where b is that and nothing else) */
static int ldl_root(const struct px_mfunc *o, const int *nd, const int *di, int v)
{
    const struct px_minsn *d, *w;
    if (v < 0 || nd[v] != 1)
        return v;
    d = &o->i[di[v]];
    if (d->guard >= 0 || d->nop != 3 || strcmp(d->text, "IADD.64 \1" "0, \1" "1, -\1" "2") || d->op[0].half || d->op[1].half || nd[d->op[2].v] != 1)
        return v;
    w = &o->i[di[d->op[2].v]];
    if (w->guard >= 0 || w->nop != 1 || strcmp(w->text, SASS_SM8X ? "LDC.64 \1" "0, c[0x0][0x20]" : "LDC.64 \1" "0, c[0x0][0x2f8]"))
        return v;
    return d->op[1].v;
}

/* PTX from the front end has one predicate, %p0, for nearly every condition: hundreds of writes of one register.
   Each value of it that is read only in the block that makes it - an unguarded write up to the next one, or
   to the block's end where the predicate is not alive beyond - gets a register of its own. Then a condition is
   a value like any other: the same comparison a little further down is not made again (cl_gvn takes
   predicates of one write, no further apart than PX_GVNPRED instructions, 64: there are seven of them) -
   ufsm's fp4 wgrad kernel asks "lane < 40" a dozen times in its inner loop, 61 comparisons where ptxas has 6.
   Was only with PX_PWEB: bench_s2b's dilated path is 9% slower so (117 ms for 107) and nothing else more than 4%
   faster; by default now (px_pweb_on), for nwc's staging loops, whose if-converted loads need it to move. px_isel_nopweb: px_compile's second try where the predicates did not suffice. PX_PWEBLOG. */
int px_pweb_on(void)
{
    return getenv("PX_NOPWEB") == 0;
}

static void cl_pweb(struct px_mfunc *o)
{
    int ni = o->ni, nv = o->nv, i, k, b, nb = 0, ch, nren = 0, ndefs = 0, v;
    int *nd, *blk, *first, *last, *lab2blk;
    unsigned char *ue, *kill, *li, *lo, *pk;
    if (px_isel_safe || px_isel_nopweb || !px_pweb_on() || ni < 4)
        return;
    nd = (int *)calloc((size_t)nv + 1, sizeof(int));
    pk = (unsigned char *)calloc((size_t)nv + 1, 1);
    for (i = 0; i < o->npack; i++) {
        pk[o->pack[i].g] = 1;
        for (k = 0; k < o->pack[i].n; k++)
            pk[o->pack[i].v[k]] = 1;
    }
    for (i = 0; i < ni; i++)
        for (k = 0; k < o->i[i].nop; k++)
            if (o->i[i].op[k].def && o->vkind[o->i[i].op[k].v] == PX_R_PRED) {
                nd[o->i[i].op[k].v]++;
                ndefs++;
                if (o->i[i].op[k].half || o->i[i].op[k].def != 1)
                    pk[o->i[i].op[k].v] = 1;
            }
    blk = (int *)malloc((size_t)(ni + 1) * sizeof(int));
    for (i = 0; i < ni; i++) {
        if (i && (o->i[i].label >= 0 || o->i[i - 1].target >= 0 || !strcmp(o->i[i - 1].text, "EXIT")))
            nb++;
        blk[i] = nb;
    }
    nb++;
    first = (int *)malloc((size_t)(2 * nb + 2) * sizeof(int));
    last = first + nb + 1;
    lab2blk = (int *)malloc((size_t)(o->nlab + 1) * sizeof(int));
    for (i = 0; i < o->nlab; i++)
        lab2blk[i] = -1;
    for (i = 0; i < ni; i++) {
        if (!i || blk[i] != blk[i - 1])
            first[blk[i]] = i;
        last[blk[i]] = i;
        if (o->i[i].label >= 0 && o->i[i].label < o->nlab)
            lab2blk[o->i[i].label] = blk[i];
    }
    ue = (unsigned char *)malloc((size_t)nb * 4);
    kill = ue + nb, li = kill + nb, lo = li + nb;
    o->vkind = (unsigned char *)realloc(o->vkind, (size_t)(nv + ndefs + 1));
    for (v = 0; v < nv; v++) {
        if (o->vkind[v] != PX_R_PRED || nd[v] < 3 || pk[v])
            continue;
        /* where v is alive at a block's end */
        memset(ue, 0, (size_t)nb * 4);
        for (b = 0; b < nb; b++)
            for (i = first[b]; i <= last[b] && !kill[b]; i++) {
                const struct px_minsn *mi = &o->i[i];
                int rd = mi->guard == v, wr = 0;
                for (k = 0; k < mi->nop; k++)
                    if (mi->op[k].v == v) {
                        if (mi->op[k].def)
                            wr = 1;
                        else
                            rd = 1;
                    }
                if (rd || (wr && mi->guard >= 0))
                    ue[b] = 1;
                else if (wr)
                    kill[b] = 1;
                if (ue[b])
                    break;
            }
        do {
            ch = 0;
            for (b = nb - 1; b >= 0; b--) {
                const struct px_minsn *m_ = &o->i[last[b]];
                int u_ = (m_->target >= 0 || !strcmp(m_->text, "EXIT")) && m_->guard < 0 && !m_->fall;
                int s0 = !u_ && b + 1 < nb ? b + 1 : -1, s1 = m_->target >= 0 && m_->target < o->nlab ? lab2blk[m_->target] : -1;
                unsigned char x = (unsigned char)((s0 >= 0 && li[s0]) || (s1 >= 0 && li[s1]) || (m_->target >= 0 && s1 < 0)), y;
                y = (unsigned char)(ue[b] || (x && !kill[b]));
                if (x != lo[b] || y != li[b])
                    lo[b] = x, li[b] = y, ch = 1;
            }
        } while (ch);
        for (b = 0; b < nb; b++) {
            int cur = v;
            for (i = first[b]; i <= last[b]; i++) {
                struct px_minsn *mi = &o->i[i];
                int wr = -1;
                if (mi->guard == v)
                    mi->guard = cur;
                for (k = 0; k < mi->nop; k++)
                    if (mi->op[k].v == v) {
                        if (mi->op[k].def)
                            wr = k;
                        else
                            mi->op[k].v = cur;
                    }
                if (wr < 0)
                    continue;
                if (mi->guard < 0) {
                    /* (a new value: its own register, if the next unguarded write is in this block or the
                       predicate is not alive behind it) */
                    int j, q, full = 0;
                    for (j = i + 1; j <= last[b] && !full; j++)
                        for (q = 0; q < o->i[j].nop; q++)
                            if (o->i[j].op[q].v == v && o->i[j].op[q].def && o->i[j].guard < 0)
                                full = 1;
                    if (full || !lo[b]) {
                        cur = o->nv++;
                        o->vkind[cur] = PX_R_PRED;
                        nren++;
                    } else
                        cur = v;
                }
                mi->op[wr].v = cur;
            }
        }
    }
    if (getenv("PX_PWEBLOG"))
        fprintf(stderr, "pweb: %d values of predicates have registers of their own (%d writes)\n", nren, ndefs);
    free(nd), free(pk), free(blk), free(first), free(lab2blk), free(ue);
}

/* A register written once, by "MOV r, <number>" without a guard, is the number itself where an instruction
   takes one in its place: the second of two that are added or multiplied (the first changes places), what
   an ISETP or FSETP compares with, what a MOV copies - where the assembler takes the instruction so. mcc's
   PTX has "mov.f32 %f22, 0f3F800000; add.f32 %f6, %f22, %f6", and the number stood in a register from there
   to its last reader: 234 MOV of a number in ufsm's loss statistics kernel where ptxas has 45, and 74
   registers for 60, three blocks on the multiprocessor for four. Behind cl_web, which makes the one write.
   The MOV goes with what nobody reads. PX_NOCIMM; PX_CIMMLOG. */
static void cl_cimm(struct px_mfunc *o)
{
    static const char *const shape[] = {"FADD", "FADD.FTZ", "FMUL", "FMUL.FTZ", "IADD", 0};
    int ni = o->ni, nv = o->nv, i, k, n = 0, nmov = 0;
    int *nd, *fake, *keep = o->phys;
    unsigned long *val;
    unsigned char *isc;
    if (px_isel_safe || getenv("PX_NOCIMM"))
        return;
    nd = (int *)calloc((size_t)(nv + 1) * 2, sizeof(int));
    fake = nd + nv + 1;
    val = (unsigned long *)calloc((size_t)nv + 1, sizeof *val);
    isc = (unsigned char *)calloc((size_t)nv + 1, 1);
    for (i = 0; i < nv; i++)
        fake[i] = o->vkind[i] == PX_R_PRED ? i % 6 : 8 + 4 * (i % 58);
    for (i = 0; i < ni; i++) {
        const struct px_minsn *mi = &o->i[i];
        for (k = 0; k < mi->nop; k++)
            if (mi->op[k].def && nd[mi->op[k].v] < 2)
                nd[mi->op[k].v]++;
        if (mi->nop == 1 && mi->guard < 0 && mi->op[0].def == 1 && !mi->op[0].half &&
            (o->vkind[mi->op[0].v] == PX_R_B32 || o->vkind[mi->op[0].v] == PX_R_F32)) {
            if (!strncmp(mi->text, "MOV \1" "0, 0x", 10) && !strchr(mi->text + 10, ' ') && !strchr(mi->text + 10, ','))
                isc[mi->op[0].v] = 1, val[mi->op[0].v] = strtoul(mi->text + 8, 0, 16) & 0xffffffffUL;
            else if (!strcmp(mi->text, "MOV \1" "0, RZ"))
                isc[mi->op[0].v] = 1, val[mi->op[0].v] = 0;
        }
    }
    for (i = 0; i < o->npack; i++) {
        isc[o->pack[i].g] = 0;
        for (k = 0; k < o->pack[i].n; k++)
            isc[o->pack[i].v[k]] = 0;
    }
    for (i = 0; i < ni; i++) {
        struct px_minsn *mi = &o->i[i], m2;
        char want[PX_MTEXT], nt[PX_MTEXT + 40], line[PX_MTEXT + 80], num[24];
        struct sass_insn si;
        const char *er = 0, *p;
        int at = -1, j;
        if (!mi->text[0])
            continue;
#define CI_C(k_) (!mi->op[k_].def && !mi->op[k_].half && isc[mi->op[k_].v] && nd[mi->op[k_].v] == 1)
        if (mi->nop == 3 && mi->op[0].def && !mi->op[1].def && !mi->op[2].def) {
            for (j = 0; shape[j] && at < 0; j++) {
                sprintf(want, "%s \1" "0, \1" "1, \1" "2", shape[j]);
                if (!strcmp(mi->text, want)) {
                    if (CI_C(2))
                        at = 2;
                    else if (CI_C(1) && !mi->op[2].half) {
                        struct px_mop t = mi->op[1];
                        mi->op[1] = mi->op[2];
                        mi->op[2] = t;
                        at = 2;
                    }
                }
            }
            if (at < 0 && (!strncmp(mi->text, "ISETP.", 6) || !strncmp(mi->text, "FSETP.", 6)) && (p = strstr(mi->text, ".AND \1" "0, PT, \1" "1, \1" "2, PT")) != 0 &&
                !strcmp(p, ".AND \1" "0, PT, \1" "1, \1" "2, PT") && !strstr(mi->text, "64") && CI_C(2))
                at = 2;
        } else if (mi->nop == 4 && mi->op[0].def && !mi->op[1].def && !mi->op[2].def && !mi->op[3].def &&
                   (!strcmp(mi->text, "FFMA \1" "0, \1" "1, \1" "2, \1" "3") || !strcmp(mi->text, "FFMA.FTZ \1" "0, \1" "1, \1" "2, \1" "3"))) {
            /* (a * b + c: one of the two that are multiplied, in the second's place; the third moves up) */
            if (!CI_C(2) && CI_C(1) && !mi->op[2].half) {
                struct px_mop t = mi->op[1];
                mi->op[1] = mi->op[2];
                mi->op[2] = t;
            }
            if (CI_C(2) && val[mi->op[2].v]) {
                char nt2[PX_MTEXT + 40], line2[PX_MTEXT + 80];
                struct sass_insn si2;
                const char *er2 = 0;
                struct px_minsn m3 = *mi;
                sprintf(nt2, "%s \1" "0, \1" "1, 0x%lx, \1" "2", strncmp(mi->text, "FFMA.FTZ", 8) ? "FFMA" : "FFMA.FTZ", val[mi->op[2].v]);
                strcpy(m3.text, nt2);
                m3.op[2] = mi->op[3];
                m3.nop = 3;
                o->phys = fake;
                px_mprint_phys(o, &m3, line2);
                o->phys = keep;
                if (px_asm(line2, 0, &si2, &er2)) {
                    *mi = m3;
                    n++;
                }
            }
        } else if (mi->nop == 4 && mi->op[0].def && !mi->op[1].def && !mi->op[2].def && !mi->op[3].def && !strcmp(mi->text, "PRMT \1" "0, \1" "1, \1" "2, \1" "3") &&
                   CI_C(2) && val[mi->op[2].v] && !getenv("PX_NOCIMMP")) {
            /* (which bytes PRMT takes: "PRMT r, a, 0x40, b", as ptxas has every one of ultra's weight-gradient kernel) */
            char nt2[PX_MTEXT + 40], line2[PX_MTEXT + 80];
            struct sass_insn si2;
            const char *er2 = 0;
            struct px_minsn m3 = *mi;
            sprintf(nt2, "PRMT \1" "0, \1" "1, 0x%lx, \1" "2", val[mi->op[2].v]);
            strcpy(m3.text, nt2);
            m3.op[2] = mi->op[3];
            m3.nop = 3;
            o->phys = fake;
            px_mprint_phys(o, &m3, line2);
            o->phys = keep;
            if (px_asm(line2, 0, &si2, &er2)) {
                *mi = m3;
                n++;
            }
        } else if (mi->nop == 2 && !strcmp(mi->text, "MOV \1" "0, \1" "1") && mi->op[0].def && !mi->op[0].half && CI_C(1) &&
                   (o->vkind[mi->op[0].v] == PX_R_B32 || o->vkind[mi->op[0].v] == PX_R_F32))
            at = 1;
#undef CI_C
        if (at < 0)
            continue;
        if (val[mi->op[at].v])
            sprintf(num, "0x%lx", val[mi->op[at].v]);
        else
            strcpy(num, "RZ");
        /* (the operand is the last one named) */
        sprintf(want, "\1%d", at);
        p = strstr(mi->text, want);
        if (!p || strstr(p + 2, want))
            continue;
        m2 = *mi;
        memcpy(nt, mi->text, (size_t)(p - mi->text));
        strcpy(nt + (p - mi->text), num);
        strcat(nt, p + 2);
        if (strlen(nt) >= PX_MTEXT - 1)
            continue;
        strcpy(m2.text, nt);
        m2.nop--;
        o->phys = fake;
        px_mprint_phys(o, &m2, line);
        o->phys = keep;
        if (!px_asm(line, 0, &si, &er))
            continue;
        *mi = m2;
        n++;
        nmov += at == 1;
    }
    if (getenv("PX_CIMMLOG"))
        fprintf(stderr, "cimm: %d numbers in place of a register (%d of them copied)\n", n, nmov);
    free(nd);
    free(val);
    free(isc);
}


/* What the front end and cl_unroll's copies write into one register again and again - the same %f for every
   channel's tanh, the same constant made anew in every copy - are values that have nothing to do with each
   other, and the one name keeps them in the order written: cl_reorder puts nothing of the second between the
   first's instructions, cl_gvn takes only registers written once, cl_licm likewise. Each value of a 32-bit
   register that is written whole and without a guard, and read only in the block that makes it - up to the
   next such write, or to the block's end where the register is not alive beyond - gets a register of its own
   (cl_pweb does the same for the predicates, where asked). PX_NOWEB; PX_WEBLOG. */
static void cl_web(struct px_mfunc *o)
{
    int ni = o->ni, nv = o->nv, i, k, b, nb = 0, ch, nren = 0, nc = 0, w, ncap;
    int *nd, *cidx, *blk, *first, *last, *lab2blk, *cur, *lastud, *tl;
    unsigned char *bad;
    unsigned *ue, *kill, *li, *lo;
    if (px_isel_safe || px_isel_noweb || getenv("PX_NOWEB") || ni < 4)
        return;
    nd = (int *)calloc((size_t)(nv + 1) * 4, sizeof(int));
    cidx = nd + nv + 1, cur = cidx + nv + 1, lastud = cur + nv + 1;
    bad = (unsigned char *)calloc((size_t)nv + 1, 1);
    for (i = 0; i < o->npack; i++) {
        bad[o->pack[i].g] = 1;
        for (k = 0; k < o->pack[i].n; k++)
            bad[o->pack[i].v[k]] = 1;
    }
    for (i = 0; i < ni; i++) {
        const struct px_minsn *mi = &o->i[i];
        for (k = 0; k < mi->nop; k++) {
            int v = mi->op[k].v;
            if (mi->op[k].half || (mi->op[k].def && mi->op[k].def != 1))
                bad[v] = 1;
            if (mi->op[k].def)
                nd[v]++;
        }
    }
    for (i = 0; i < nv; i++) {
        int kd = o->vkind[i];
        cidx[i] = -1;
        if (!bad[i] && nd[i] >= 2 && (kd <= PX_R_B32 || kd == PX_R_F32))
            cidx[i] = nc++;
    }
    if (!nc) {
        free(nd), free(bad);
        return;
    }
    w = (nc + 31) / 32;
    blk = (int *)malloc((size_t)(ni + 1) * sizeof(int));
    for (i = 0; i < ni; i++) {
        if (i && (o->i[i].label >= 0 || o->i[i - 1].target >= 0 || !strcmp(o->i[i - 1].text, "EXIT")))
            nb++;
        blk[i] = nb;
    }
    nb++;
    first = (int *)malloc((size_t)(2 * nb + 2) * sizeof(int));
    last = first + nb + 1;
    lab2blk = (int *)malloc((size_t)(o->nlab + 1) * sizeof(int));
    for (i = 0; i < o->nlab; i++)
        lab2blk[i] = -1;
    for (i = 0; i < ni; i++) {
        if (!i || blk[i] != blk[i - 1])
            first[blk[i]] = i;
        last[blk[i]] = i;
        if (o->i[i].label >= 0 && o->i[i].label < o->nlab)
            lab2blk[o->i[i].label] = blk[i];
    }
    ue = (unsigned *)calloc((size_t)nb * 4 * (size_t)w + 1, sizeof(unsigned));
    kill = ue + (size_t)nb * w, li = kill + (size_t)nb * w, lo = li + (size_t)nb * w;
#define WB(a, b_, c_) ((a)[(size_t)(b_) * w + ((c_) >> 5)])
    for (b = 0; b < nb; b++)
        for (i = first[b]; i <= last[b]; i++) {
            const struct px_minsn *mi = &o->i[i];
            int c;
            /* (reads first: an instruction may read what it writes) */
            if (mi->guard >= 0 && (c = cidx[mi->guard]) >= 0 && !(WB(kill, b, c) >> (c & 31) & 1))
                WB(ue, b, c) |= 1u << (c & 31);
            for (k = 0; k < mi->nop; k++)
                if ((c = cidx[mi->op[k].v]) >= 0 && (!mi->op[k].def || mi->guard >= 0) && !(WB(kill, b, c) >> (c & 31) & 1))
                    WB(ue, b, c) |= 1u << (c & 31);
            for (k = 0; k < mi->nop; k++)
                if ((c = cidx[mi->op[k].v]) >= 0 && mi->op[k].def && mi->guard < 0)
                    WB(kill, b, c) |= 1u << (c & 31);
        }
    do {
        ch = 0;
        for (b = nb - 1; b >= 0; b--) {
            const struct px_minsn *m_ = &o->i[last[b]];
            int u_ = (m_->target >= 0 || !strcmp(m_->text, "EXIT")) && m_->guard < 0 && !m_->fall;
            int s0 = !u_ && b + 1 < nb ? b + 1 : -1, s1 = m_->target >= 0 && m_->target < o->nlab ? lab2blk[m_->target] : -1;
            int all = m_->target >= 0 && s1 < 0; /* (a branch to somewhere not known: everything is alive) */
            for (k = 0; k < w; k++) {
                unsigned x = all ? ~0u : (s0 >= 0 ? li[(size_t)s0 * w + k] : 0) | (s1 >= 0 ? li[(size_t)s1 * w + k] : 0);
                unsigned y = ue[(size_t)b * w + k] | (x & ~kill[(size_t)b * w + k]);
                if (x != lo[(size_t)b * w + k] || y != li[(size_t)b * w + k])
                    lo[(size_t)b * w + k] = x, li[(size_t)b * w + k] = y, ch = 1;
            }
        }
    } while (ch);
    /* (at most one new register for each write) */
    ncap = nv;
    for (i = 0; i < nv; i++)
        if (cidx[i] >= 0)
            ncap += nd[i];
    o->vkind = (unsigned char *)realloc(o->vkind, (size_t)ncap + 1);
    tl = (int *)malloc((size_t)(nv + 1) * sizeof(int));
    for (i = 0; i < nv; i++)
        cur[i] = -1, lastud[i] = -1;
    for (b = 0; b < nb; b++) {
        int nt = 0;
        for (i = first[b]; i <= last[b]; i++) {
            const struct px_minsn *mi = &o->i[i];
            for (k = 0; k < mi->nop; k++)
                if (cidx[mi->op[k].v] >= 0 && mi->op[k].def && mi->guard < 0) {
                    if (lastud[mi->op[k].v] < 0)
                        tl[nt++] = mi->op[k].v;
                    lastud[mi->op[k].v] = i;
                }
        }
        for (i = first[b]; i <= last[b]; i++) {
            struct px_minsn *mi = &o->i[i];
            int wr = -1, v;
            if (mi->guard >= 0 && mi->guard < nv && cur[mi->guard] >= 0)
                mi->guard = cur[mi->guard];
            for (k = 0; k < mi->nop; k++) {
                v = mi->op[k].v;
                if (v >= nv || cidx[v] < 0)
                    continue;
                if (mi->op[k].def && wr < 0 && mi->guard < 0)
                    wr = k;
                else if (cur[v] >= 0)
                    mi->op[k].v = cur[v];
            }
            if (wr < 0)
                continue;
            v = mi->op[wr].v;
            if (i < lastud[v] || !(WB(lo, b, cidx[v]) >> (cidx[v] & 31) & 1)) {
                cur[v] = o->nv++;
                o->vkind[cur[v]] = o->vkind[v];
                mi->op[wr].v = cur[v];
                nren++;
            } else
                cur[v] = -1;
        }
        for (k = 0; k < nt; k++)
            cur[tl[k]] = -1, lastud[tl[k]] = -1;
    }
#undef WB
    if (getenv("PX_WEBLOG"))
        fprintf(stderr, "web: %d values have registers of their own (%d registers written more than once, %d before, %d now)\n", nren, nc, nv, o->nv);
    free(nd), free(bad), free(blk), free(first), free(lab2blk), free(ue), free(tl);
}

/* A load from shared memory of what the thread loaded from the same place before, in the same straight line, with
   nothing between that writes memory, waits for other threads (BAR, WARPSYNC, a fence) or is not known, is a copy
   of the first load's register, as ptxas has it: the weight gradient kernel of nwc's conv step names 256 words
   where 128 are different. The two must be of 32 or 64 bits, without a guard, into registers written once, from
   a base register written once. PX_NOLDSCSE; PX_LDSCSELOG. */
/* where an LDSM reads: its base register and offset */
static int ldsm_place(const struct px_minsn *mi, int *base, long *off)
{
    const char *b = strchr(mi->text, '[');
    char *e;
    if (!b || b[1] != 1 || b[2] < '0' || b[2] >= '0' + mi->nop)
        return 0;
    *base = mi->op[b[2] - '0'].v;
    b += 3;
    *off = 0;
    if (*b == ']')
        return 1;
    if ((b[0] != '+' && b[0] != '-') || b[1] != '0' || b[2] != 'x')
        return 0;
    *off = strtol(b + 3, &e, 16);
    if (b[0] == '-')
        *off = -*off;
    return *e == ']';
}

/* v is read only after instruction i, in the straight line that i is in */
static int ls_late(const struct px_mfunc *o, int i, int v)
{
    int a, x, end = 0;
    for (a = 0; a < o->ni; a++) {
        if (a > i && (o->i[a].label >= 0 || (o->i[a - 1].target >= 0 || !strcmp(o->i[a - 1].text, "EXIT"))))
            end = 1;
        for (x = 0; x < o->i[a].nop; x++)
            if (o->i[a].op[x].v == v && !o->i[a].op[x].def && (a <= i || end))
                return 0;
    }
    return 1;
}

#define LS_MAX 256 /* (64 left the weight gradient kernel's last 64 of 192 loads as they were) */
static void cl_ldscse(struct px_mfunc *o)
{
    int ni = o->ni, i, j, k, n = 0, nt = 0, ngone = 0;
    int *nd, tb[LS_MAX], ti[LS_MAX], tw[LS_MAX];
    unsigned char *pk = 0;
    long to[LS_MAX];
    if (getenv("PX_NOLDSCSE") || px_isel_safe || ni < 2)
        return;
    nd = (int *)calloc((size_t)o->nv + 1, sizeof(int));
    if (o->npack && !getenv("PX_NOLDSCSEPK")) {
        pk = (unsigned char *)calloc((size_t)o->nv + 1, 1);
        for (i = 0; i < o->npack; i++) {
            pk[o->pack[i].g] = 1;
            for (k = 0; k < o->pack[i].n; k++)
                pk[o->pack[i].v[k]] = 1;
        }
    }
    for (i = 0; i < ni; i++)
        for (k = 0; k < o->i[i].nop; k++)
            if (o->i[i].op[k].def)
                nd[o->i[i].op[k].v] += o->i[i].op[k].half || o->i[i].op[k].def != 1 || o->i[i].guard >= 0 ? 2 : 1;
    for (i = 0; i < ni; i++) {
        struct px_minsn *mi = &o->i[i];
        const char *t = mi->text;
        int b, w, hit = -1;
        long off;
        if (mi->label >= 0 || (i && (o->i[i - 1].target >= 0 || !strcmp(o->i[i - 1].text, "EXIT"))))
            nt = 0;
        if (!strncmp(t, "LDSM.16.", 8) && pk && mi->guard < 0 && mi->nop == 5 && ldsm_place(mi, &b, &off) && b >= 0 && nd[b] == 1 &&
            !getenv("PX_NOLDSMCSE")) {
            /* (a matrix load of what was loaded before goes, and the readers of its pack read the first's: nwc's
               fp8 conv kernels load 108 fragments of which 81 are different, as ptxas has them. PX_NOLDSMCSE) */
            int kw = t[9] == 'T' ? 1001 : 1000, ok = 1, a, x;
            for (k = 0; k < 5; k++)
                if ((k != 1) != (mi->op[k].def == 1) || mi->op[k].half || (k != 1 && (nd[mi->op[k].v] != 1 || !pk[mi->op[k].v])))
                    ok = 0;
            if (!ok)
                continue;
            for (j = 0; j < nt && hit < 0; j++)
                if (tb[j] == b && to[j] == off && tw[j] == kw)
                    hit = j;
            for (k = 0; k < 5 && hit >= 0; k++)
                if (k != 1 && !ls_late(o, i, mi->op[k].v))
                    hit = -1;
            if (hit >= 0) {
                const struct px_minsn *f = &o->i[ti[hit]];
                for (a = 0; a < ni; a++)
                    if (a != i)
                        for (x = 0; x < o->i[a].nop; x++)
                            for (k = 0; k < 5; k++)
                                if (k != 1 && o->i[a].op[x].v == mi->op[k].v) {
                                    o->i[a].op[x].v = f->op[k].v;
                                    break;
                                }
                mi->text[0] = 0;
                mi->nop = 0;
                ngone++;
                n++;
            } else if (nt < LS_MAX) {
                tb[nt] = b, to[nt] = off, tw[nt] = kw, ti[nt] = i;
                nt++;
            }
            continue;
        }
        if (!strncmp(t, "LDS", 3) && (t[3] == ' ' || !strncmp(t + 3, ".64 ", 4) || ((t[4] == 'U' || t[4] == 'S') && !getenv("PX_NOLDSCSE8"))) &&
            mi->guard < 0 && mi->nop == 2 && mi->op[0].def == 1 &&
            !mi->op[0].half && !mi->op[1].def && nd[mi->op[0].v] == 1 && dse_place(mi, &b, &off, &w) && w != 16 && b >= 0 && nd[b] == 1) {
            /* (and loads of bytes and halves: nwc's fp8 conv kernels load 216 bytes of which 90 are different.
               PX_NOLDSCSE8) */
            int kw = w < 4 ? (t[4] == 'S' ? 200 : 100) + w : w;
            for (j = 0; j < nt && hit < 0; j++)
                if (tb[j] == b && to[j] == off && tw[j] == kw && o->vkind[o->i[ti[j]].op[0].v] == o->vkind[mi->op[0].v])
                    hit = j;
            if (hit >= 0 && pk && pk[mi->op[0].v] && !pk[o->i[ti[hit]].op[0].v] && ls_late(o, i, mi->op[0].v)) {
                /* (the later load writes a member of a pack and the first a register of its own: the first
                   writes the member instead and its readers read that, the later one goes - else the member
                   was a copy of it and the product waited for the MOV, two in each of the eight steps of
                   nwc's weight gradient loop where ptxas loads the pair in place. PX_NOLDSCSEPK) */
                int u = o->i[ti[hit]].op[0].v, v = mi->op[0].v, a, x;
                for (a = 0; a < ni; a++)
                    for (x = 0; x < o->i[a].nop; x++)
                        if (o->i[a].op[x].v == u)
                            o->i[a].op[x].v = v;
                mi->text[0] = 0;
                mi->nop = 0;
                ngone++;
                n++;
            } else if (hit >= 0) {
                sprintf(mi->text, w == 8 ? "MOV.64 \1" "0, \1" "1" : "MOV \1" "0, \1" "1");
                mi->op[1] = o->i[ti[hit]].op[0];
                mi->op[1].def = 0;
                n++;
            } else if (nt < LS_MAX) {
                tb[nt] = b, to[nt] = off, tw[nt] = kw, ti[nt] = i;
                nt++;
            }
            continue;
        }
        if (mi->target >= 0 || strstr(t, "CALL") || !strncmp(t, "LDGSTS", 6) || !strncmp(t, "BAR", 3) || !strncmp(t, "WARPSYNC", 8) ||
            !strncmp(t, "MEMBAR", 6) || !strncmp(t, "FENCE", 5) || !strncmp(t, "SYNCS", 5) || !strncmp(t, "ATOM", 4) || !strncmp(t, "RED", 3) ||
            !strncmp(t, "ERRBAR", 6) || !strncmp(t, "CCTL", 4) || strchr(t, '%') ||
            (strchr(t, '[') && strncmp(t, "LDS", 3) && strncmp(t, "LDG", 3) && strncmp(t, "LDC", 3)))
            nt = 0;
    }
    if (ngone) {
        for (i = 0, k = 0; i < ni; i++)
            if (o->i[i].text[0] || o->i[i].label >= 0)
                { if (k != i) o->i[k] = o->i[i]; k++; }
        o->ni = k;
    }
    if (getenv("PX_LDSCSELOG"))
        fprintf(stderr, "ldscse: %d loads from shared memory are copies (%d of them gone into packs)\n", n, ngone);
    free(nd), free(pk);
}

/* A load from global memory of what a load before it read - the same text, the same address register (written once), no
   store to global or generic memory, atomic, barrier, fence or call between, in the same straight line - is a copy of
   the first one's result, as ptxas has it: nwc's GroupNorm + SiLU staging read each channel's mean, scale, weight and
   bias once for each of the two elements of a word (the weight gradient kernel of winding, 290 loads of which 222 are
   different). PX_NOLDGCSE; PX_LDGCSELOG: how many */
#define LG_MAX 256
static void cl_ldgcse(struct px_mfunc *o)
{
    int ni = o->ni, i, j, k, n = 0, nt = 0, ti[LG_MAX];
    int *nd;
    if (getenv("PX_NOLDGCSE") || px_isel_safe || ni < 2)
        return;
    nd = (int *)calloc((size_t)o->nv + 1, sizeof(int));
    for (i = 0; i < ni; i++)
        for (k = 0; k < o->i[i].nop; k++)
            if (o->i[i].op[k].def)
                nd[o->i[i].op[k].v] += o->i[i].op[k].half || o->i[i].op[k].def != 1 || o->i[i].guard >= 0 ? 2 : 1;
    for (i = 0; i < ni; i++) {
        struct px_minsn *mi = &o->i[i];
        const char *t = mi->text;
        int hit = -1, w;
        if (mi->label >= 0 || (i && (o->i[i - 1].target >= 0 || !strcmp(o->i[i - 1].text, "EXIT"))))
            nt = 0;
        if (!strncmp(t, "LDG.E", 5) && (t[5] == ' ' || !strncmp(t + 5, ".64 ", 4) || !strncmp(t + 5, ".CONSTANT ", 10) ||
                                         !strncmp(t + 5, ".64.CONSTANT ", 13)) &&
            mi->guard < 0 && mi->nop == 2 && mi->op[0].def == 1 && !mi->op[0].half && !mi->op[1].def && nd[mi->op[0].v] == 1 &&
            nd[mi->op[1].v] == 1) {
            w = !strncmp(t + 5, ".64", 3) ? 8 : 4;
            for (j = 0; j < nt && hit < 0; j++) {
                const struct px_minsn *f = &o->i[ti[j]];
                if (f->op[1].v == mi->op[1].v && !strcmp(f->text, t) && o->vkind[f->op[0].v] == o->vkind[mi->op[0].v])
                    hit = j;
            }
            if (hit >= 0) {
                sprintf(mi->text, w == 8 ? "MOV.64 \1" "0, \1" "1" : "MOV \1" "0, \1" "1");
                mi->op[1] = o->i[ti[hit]].op[0];
                mi->op[1].def = 0;
                n++;
            } else if (nt < LG_MAX)
                ti[nt++] = i;
            continue;
        }
        if (mi->target >= 0 || strstr(t, "CALL") || !strncmp(t, "BAR", 3) || !strncmp(t, "MEMBAR", 6) || !strncmp(t, "FENCE", 5) ||
            !strncmp(t, "SYNCS", 5) || !strncmp(t, "ATOM", 4) || !strncmp(t, "RED", 3) || !strncmp(t, "ERRBAR", 6) || !strncmp(t, "CCTL", 4) ||
            !strncmp(t, "STG", 3) || !strncmp(t, "ST ", 3) || !strncmp(t, "ST.", 3) || !strncmp(t, "SUST", 4) || strchr(t, '%') ||
            !strcmp(t, "EXIT"))
            nt = 0;
    }
    if (getenv("PX_LDGCSELOG"))
        fprintf(stderr, "ldgcse: %d loads from global memory are copies\n", n);
    free(nd);
}

#define LC_MAX 256
#define LC_W (LC_MAX / 32)
static void cl_ldlcse(struct px_mfunc *o)
{
    int ni = o->ni, i, k, n = 0, nc = 0, nb = 0, b, ch, round;
    int ci[LC_MAX], croot[LC_MAX], cw[LC_MAX], *nd, *di, *blk, *first, *last, *lab2blk, *cand;
    long co[LC_MAX];
    unsigned *in, *out, cur[LC_W];
    if (getenv("PX_NOLDLCSE") || px_isel_safe || ni < 2)
        return;
    nd = (int *)calloc((size_t)o->nv + 1, sizeof(int));
    di = (int *)calloc((size_t)o->nv + 1, sizeof(int));
    cand = (int *)malloc((size_t)(ni + 1) * sizeof(int));
    for (i = 0; i < ni; i++)
        for (k = 0; k < o->i[i].nop; k++)
            if (o->i[i].op[k].def) {
                nd[o->i[i].op[k].v] += o->i[i].op[k].half || o->i[i].op[k].def != 1 || o->i[i].guard >= 0 ? 2 : 1;
                di[o->i[i].op[k].v] = i;
            }
    /* the loads that may stand for later ones: of 32 or 64 bits, without a guard, into a register written
       nowhere else, by a register written once */
    for (i = 0; i < ni; i++) {
        const struct px_minsn *mi = &o->i[i];
        int lb, lw;
        long lo;
        cand[i] = -1;
        if (strncmp(mi->text, "LDL", 3) || mi->guard >= 0 || mi->nop < 1 || mi->nop > 2 || mi->op[0].def != 1 || mi->op[0].half || nd[mi->op[0].v] != 1 ||
            !dse_place(mi, &lb, &lo, &lw) || (lw != 4 && lw != 8) || nc == LC_MAX)
            continue;
        if (lb >= 0) {
            lb = ldl_root(o, nd, di, lb);
            if (nd[lb] != 1)
                continue;
        }
        ci[nc] = i, croot[nc] = lb, co[nc] = lo, cw[nc] = lw;
        cand[i] = nc++;
    }
    if (nc < 2) {
        free(nd), free(di), free(cand);
        return;
    }
    blk = (int *)malloc((size_t)(ni + 1) * sizeof(int));
    for (i = 0; i < ni; i++) {
        if (i && (o->i[i].label >= 0 || o->i[i - 1].target >= 0 || !strcmp(o->i[i - 1].text, "EXIT")))
            nb++;
        blk[i] = nb;
    }
    nb++;
    first = (int *)malloc((size_t)(2 * nb + 2) * sizeof(int));
    last = first + nb + 1;
    lab2blk = (int *)malloc((size_t)(o->nlab + 1) * sizeof(int));
    for (i = 0; i < o->nlab; i++)
        lab2blk[i] = -1;
    for (i = 0; i < ni; i++) {
        if (!i || blk[i] != blk[i - 1])
            first[blk[i]] = i;
        last[blk[i]] = i;
        if (o->i[i].label >= 0 && o->i[i].label < o->nlab)
            lab2blk[o->i[i].label] = blk[i];
    }
    in = (unsigned *)malloc((size_t)nb * 2 * LC_W * sizeof(unsigned));
    out = in + (size_t)nb * LC_W;
    memset(out, 0xff, (size_t)nb * LC_W * sizeof(unsigned));
    /* which of them have been done, and the frame not written where they read, wherever a block is come
       to from (round 99: the loads are made copies) */
    for (round = 0; round < 100; round++) {
        memset(in, 0xff, (size_t)nb * LC_W * sizeof(unsigned));
        memset(in, 0, LC_W * sizeof(unsigned));
        for (b = 0; b < nb; b++) {
            const struct px_minsn *m_ = &o->i[last[b]];
            int u_ = (m_->target >= 0 || !strcmp(m_->text, "EXIT")) && m_->guard < 0 && !m_->fall;
            int s0 = !u_ && b + 1 < nb ? b + 1 : -1, s1 = m_->target >= 0 && m_->target < o->nlab ? lab2blk[m_->target] : -1;
            /* (a branch to a label that is not here: anything may be behind it) */
            if (m_->target >= 0 && s1 < 0)
                memset(out + (size_t)b * LC_W, 0, LC_W * sizeof(unsigned));
            for (k = 0; k < LC_W; k++) {
                if (s0 >= 0)
                    in[(size_t)s0 * LC_W + k] &= out[(size_t)b * LC_W + k];
                if (s1 >= 0)
                    in[(size_t)s1 * LC_W + k] &= out[(size_t)b * LC_W + k];
            }
        }
        ch = 0;
        for (b = 0; b < nb; b++) {
            memcpy(cur, in + (size_t)b * LC_W, sizeof cur);
            for (i = first[b]; i <= last[b]; i++) {
                struct px_minsn *mi = &o->i[i];
                const char *t = mi->text;
                int lb, lw, isl = !strncmp(t, "LDL", 3), iss = !strncmp(t, "STL", 3);
                long lo;
                if (strstr(t, "CALL") || (strchr(t, '[') && !isl && !iss && strncmp(t, "LDS", 3) && strncmp(t, "STS", 3) && strncmp(t, "LDG", 3) &&
                                           strncmp(t, "STG", 3) && strncmp(t, "LDC", 3)))
                    memset(cur, 0, sizeof cur);
                if (iss) {
                    if (!dse_place(mi, &lb, &lo, &lw))
                        memset(cur, 0, sizeof cur);
                    else {
                        if (lb >= 0)
                            lb = ldl_root(o, nd, di, lb);
                        for (k = 0; k < nc; k++)
                            if (croot[k] != lb || (co[k] < lo + lw && lo < co[k] + cw[k]))
                                cur[k / 32] &= ~(1u << (k % 32));
                    }
                }
                if (cand[i] >= 0) {
                    int c = cand[i], hit = -1;
                    if (round == 99) {
                        for (k = 0; k < nc && hit < 0; k++)
                            if (k != c && (cur[k / 32] >> (k % 32) & 1) && croot[k] == croot[c] && co[k] == co[c] && cw[k] == cw[c] &&
                                !strncmp(o->i[ci[k]].text, "LDL", 3) && o->vkind[o->i[ci[k]].op[0].v] == o->vkind[mi->op[0].v])
                                hit = k;
                        if (hit >= 0) {
                            sprintf(mi->text, cw[c] == 8 ? "MOV.64 \1" "0, \1" "1" : "MOV \1" "0, \1" "1");
                            mi->nop = 2;
                            mi->op[1] = o->i[ci[hit]].op[0];
                            mi->op[1].def = 0;
                            n++;
                        }
                    }
                    cur[c / 32] |= 1u << (c % 32);
                }
            }
            if (round < 99 && memcmp(cur, out + (size_t)b * LC_W, sizeof cur)) {
                memcpy(out + (size_t)b * LC_W, cur, sizeof cur);
                ch = 1;
            }
        }
        if (round == 99)
            break;
        if (!ch)
            round = 98;
    }
    if (getenv("PX_LDLCSELOG"))
        fprintf(stderr, "ldlcse: %d of %d loads from the frame are copies\n", n, nc);
    free(nd), free(di), free(cand), free(blk), free(first), free(lab2blk), free(in);
}

/* A vector the selection gathered part by part ("MOV t, a; MOV t.x, b; ..." into a register of 64 or 128 bits) whose
   parts are, through copies, the members of a pack in their order is that pack: what reads it reads the pack, and the
   copies go (PX_NOPACKCP; PX_PACKCPLOG). The front end writes the A fragment of each of a loop's eight products anew
   ("shl %r15, %r7, 2" before each one), the first product's vector became the pack and the other seven, sharing two
   of its members, could not be packs of their own: each gathered four copies, 32 MOV in the loop where ptxas has none
   and the products waited on them. After cl_gvn the gathered values are copies of the pack's. */
static int pc_root(const struct px_mfunc *o, const int *ndef, const int *dix, int v)
{
    int n;
    for (n = 0; n < 16 && v >= 0 && v < o->nv && ndef[v] == 1; n++) {
        const struct px_minsn *d = &o->i[dix[v]];
        if (d->guard >= 0 || d->nop != 2 || strcmp(d->text, "MOV \1" "0, \1" "1") || d->op[0].half || d->op[1].half || d->op[1].def ||
            cl_width(o->vkind[d->op[1].v]) != 1 || cl_width(o->vkind[v]) != 1)
            break;
        v = d->op[1].v;
    }
    return v;
}

static void cl_packcp(struct px_mfunc *o)
{
    int nv = o->nv, i, k, q, nrep = 0, ngone = 0;
    int *ndef, *dix, *part;
    unsigned char *pk;
    if (getenv("PX_NOPACKCP") || !o->npack)
        return;
    ndef = (int *)calloc((size_t)nv + 1, sizeof(int));
    dix = (int *)calloc((size_t)nv + 1, sizeof(int));
    part = (int *)malloc(((size_t)nv + 1) * 4 * sizeof(int));
    pk = (unsigned char *)calloc((size_t)nv + 1, 1);
    for (i = 0; i < o->npack; i++) {
        pk[o->pack[i].g] = 1;
        for (k = 0; k < o->pack[i].n; k++)
            pk[o->pack[i].v[k]] = 1;
    }
    for (i = 0; i < nv * 4; i++)
        part[i] = -1;
    for (i = 0; i < o->ni; i++)
        for (k = 0; k < o->i[i].nop; k++)
            if (o->i[i].op[k].def) {
                int v = o->i[i].op[k].v;
                ndef[v]++;
                dix[v] = i;
            }
    /* the gathered ones: written only by unguarded part copies, each part once */
    for (i = 0; i < o->ni; i++) {
        const struct px_minsn *mi = &o->i[i];
        int t, h;
        if (mi->nop < 1 || !mi->op[0].def)
            continue;
        t = mi->op[0].v;
        if (pk[t] || (o->vkind[t] != PX_R_B64 && o->vkind[t] != PX_R_B128))
            continue;
        h = mi->op[0].half;
        if (mi->guard >= 0 || mi->nop != 2 || strcmp(mi->text, "MOV \1" "0, \1" "1") || mi->op[1].half || mi->op[1].def || h > 3 || part[t * 4 + h] != -1 ||
            cl_width(o->vkind[mi->op[1].v]) != 1)
            part[t * 4 + 0] = -2; /* (written otherwise: not one) */
        else if (part[t * 4 + 0] != -2)
            part[t * 4 + h] = mi->op[1].v;
    }
    for (q = 0; q < nv; q++) {
        int n = o->vkind[q] == PX_R_B128 ? 4 : o->vkind[q] == PX_R_B64 ? 2 : 0, p, ok, src[4], j;
        if (!n || pk[q] || part[q * 4] < 0)
            continue;
        for (k = 0; k < n; k++)
            if ((src[k] = part[q * 4 + k]) < 0)
                break;
        if (k < n || ndef[q] != n)
            continue;
        for (k = 0; k < n; k++)
            src[k] = pc_root(o, ndef, dix, src[k]);
        for (p = 0; p < o->npack; p++) {
            const struct px_pack *pp = &o->pack[p];
            if (pp->n != n)
                continue;
            ok = 1;
            for (k = 0; k < n && ok; k++)
                ok = pc_root(o, ndef, dix, pp->v[k]) == src[k] && ndef[pp->v[k]] == 1;
            if (ok)
                break;
        }
        if (p == o->npack)
            continue;
        /* the readers read the pack: its first member as the vector, the others after the operands */
        for (i = 0; i < o->ni; i++) {
            struct px_minsn *mi = &o->i[i];
            int rd = 0;
            for (k = 0; k < mi->nop; k++)
                if (mi->op[k].v == q && !mi->op[k].def)
                    rd = 1;
            if (!rd)
                continue;
            if (mi->nop + n - 1 > PX_MAXOPS)
                break;
            for (k = 0; k < mi->nop; k++)
                if (mi->op[k].v == q && !mi->op[k].def)
                    mi->op[k].v = o->pack[p].v[0], mi->op[k].half = 0;
            for (j = 1; j < n; j++) {
                mi->op[mi->nop].v = o->pack[p].v[j];
                mi->op[mi->nop].def = 0;
                mi->op[mi->nop].half = 0;
                mi->nop++;
            }
        }
        if (i < o->ni)
            continue; /* (an instruction with no room: it stays as it was, and the copies too) */
        for (i = 0; i < o->ni; i++)
            if (o->i[i].nop >= 1 && o->i[i].op[0].v == q && o->i[i].op[0].def) {
                o->i[i].text[0] = 0;
                o->i[i].nop = 0;
                ngone++;
            }
        nrep++;
    }
    if (ngone) {
        for (i = 0, k = 0; i < o->ni; i++)
            if (o->i[i].text[0] || o->i[i].label >= 0)
                { if (k != i) o->i[k] = o->i[i]; k++; }
        o->ni = k;
    }
    if (getenv("PX_PACKCPLOG"))
        fprintf(stderr, "packcp: %d gathered vectors are packs, %d copies go\n", nrep, ngone);
    free(ndef), free(dix), free(part), free(pk);
}

/* Two logic operations as one: "LOP3.LUT t, x, y, RZ, f" whose result only "LOP3.LUT d, t, z, RZ, g" (or with t in the
   second place) reads, over three sources at most - registers, or one number, which goes in the middle - is one
   "LOP3.LUT d, a, b, c, h", h the table of g after f over the three (cl_lop3; PX_LOP3F, PX_LOP3LOG). ptxas has 56
   LOP3 of three sources in the loop of ultra's wgrad prep kernel, which packs and unpacks fp4 with masks and shifts, and
   164 in all there, where we had 225 of two. Only with PX_LOP3F: measured mixed. */
struct l3s {
    int kind; /* 0 RZ, 1 register (v), 2 number (imm) */
    int v;
    unsigned long imm;
};

static int l3_parse(const struct px_minsn *mi, struct l3s src[3], int *lut)
{
    const char *p = mi->text;
    int k;
    if (strncmp(p, "LOP3.LUT \1", 10) || mi->guard >= 0 || mi->nop < 1 || !mi->op[0].def || mi->op[0].half || mi->op[0].def == 3)
        return 0;
    p += 11; /* (past "LOP3.LUT \1" and the digit) */
    for (k = 0; k < 3; k++) {
        if (strncmp(p, ", ", 2))
            return 0;
        p += 2;
        if (!strncmp(p, "RZ", 2) && (p[2] == ',')) {
            src[k].kind = 0;
            p += 2;
        } else if (p[0] == '\1' && p[1] >= '0' && p[1] <= '9') {
            int o = p[1] - '0';
            if (o >= mi->nop || mi->op[o].def || mi->op[o].half)
                return 0;
            src[k].kind = 1;
            src[k].v = mi->op[o].v;
            p += 2;
        } else if (!strncmp(p, "0x", 2)) {
            char *e;
            src[k].kind = 2;
            src[k].imm = strtoul(p, &e, 16);
            p = e;
        } else
            return 0;
    }
    if (strncmp(p, ", 0x", 4))
        return 0;
    {
        char *e;
        *lut = (int)strtol(p + 2, &e, 16);
        p = e;
    }
    return !strcmp(p, ", !PT");
}

/* the table of src's slots evaluated with lut, each slot's table given */
static int l3_eval(int lut, int ta, int tb, int tc)
{
    int r = 0, i;
    for (i = 0; i < 8; i++)
        if (lut >> (((ta >> i) & 1) << 2 | ((tb >> i) & 1) << 1 | ((tc >> i) & 1)) & 1)
            r |= 1 << i;
    return r;
}

/* LOP3 on 32-bit values */
static unsigned l3_val(unsigned a, unsigned b, unsigned c, int lut)
{
    unsigned r = 0;
    int i;
    for (i = 0; i < 32; i++)
        if (lut >> (((a >> i) & 1) << 2 | ((b >> i) & 1) << 1 | ((c >> i) & 1)) & 1)
            r |= 1u << i;
    return r;
}

/* a source's value with the variables given values */
static unsigned l3_srcval(const struct l3s *c, const struct l3s *vars, int nvar, const unsigned *val)
{
    int x;
    if (c->kind == 0)
        return 0;
    if (c->kind == 2)
        return (unsigned)c->imm;
    for (x = 0; x < nvar; x++)
        if (vars[x].kind == 1 && vars[x].v == c->v)
            return val[x];
    return 0;
}

/* the table a source stands for: RZ none, a variable its slot's (a 0xf0, b 0xcc, c 0xaa) */
static int l3_tab(const struct l3s *c, const struct l3s *vars, int nvar, const int *slot)
{
    int x, q;
    if (c->kind == 0)
        return 0;
    for (x = 0; x < nvar; x++)
        if (vars[x].kind == c->kind && (c->kind == 1 ? vars[x].v == c->v : vars[x].imm == c->imm))
            break;
    for (q = 0; q < 3; q++)
        if (slot[q] == x)
            return q == 0 ? 0xf0 : q == 1 ? 0xcc : 0xaa;
    return 0;
}

static void cl_lop3(struct px_mfunc *o)
{
    int nv = o->nv, i, j, k, n = 0, round;
    int *nuse, *ndef, *dix;
    if (!getenv("PX_LOP3F"))
        return; /* (off: on an RTX PRO 4500 conv_k<1,0> was 2.9% faster with it and conv_k<1,2> 8% slower) */
    nuse = (int *)calloc((size_t)nv + 1, sizeof(int));
    ndef = (int *)calloc((size_t)nv + 1, sizeof(int));
    dix = (int *)calloc((size_t)nv + 1, sizeof(int));
    for (round = 0; round < 3; round++) {
        int did = 0;
        memset(nuse, 0, (size_t)(nv + 1) * sizeof(int));
        memset(ndef, 0, (size_t)(nv + 1) * sizeof(int));
        for (i = 0; i < o->ni; i++) {
            const struct px_minsn *mi = &o->i[i];
            if (mi->guard >= 0 && mi->guard < nv)
                nuse[mi->guard]++;
            for (k = 0; k < mi->nop; k++) {
                int v = mi->op[k].v;
                if (v >= nv)
                    continue;
                if (mi->op[k].def)
                    ndef[v]++, dix[v] = i;
                else
                    nuse[v]++;
            }
        }
        for (i = 0; i < o->npack; i++) {
            nuse[o->pack[i].g] += 2;
            for (k = 0; k < o->pack[i].n; k++)
                nuse[o->pack[i].v[k]] += 2;
        }
        for (j = 0; j < o->ni; j++) {
            struct px_minsn *g = &o->i[j], *f, nw;
            struct l3s gs[3], fs[3], vars[3];
            int gl, fl, t = -1, nvar = 0, ta, tb, tc, slot[3], h, nimm = 0, q, x, pos, tf, ok = 1;
            if (!l3_parse(g, gs, &gl) || cl_width(o->vkind[g->op[0].v]) != 1)
                continue;
            /* (a source that is a single-use LOP3 of the same block, before it) */
            for (k = 0; k < 3 && t < 0; k++)
                if (gs[k].kind == 1 && gs[k].v < nv && ndef[gs[k].v] == 1 && nuse[gs[k].v] == 1 && dix[gs[k].v] < j &&
                    cl_width(o->vkind[gs[k].v]) == 1)
                    t = k;
            if (t < 0)
                continue;
            f = &o->i[dix[gs[t].v]];
            if (!l3_parse(f, fs, &fl) || f->label >= 0)
                continue;
            for (x = dix[gs[t].v] + 1; x < j && ok; x++) /* (no label or branch between: one straight line) */
                if (o->i[x].label >= 0 || o->i[x].target >= 0)
                    ok = 0;
            if (!ok)
                continue;
            /* the variables: the sources of f and the other sources of g, each once */
            for (q = 0; q < 6 && ok; q++) {
                const struct l3s *c = q < 3 ? &fs[q] : &gs[q - 3];
                if (q >= 3 && q - 3 == t)
                    continue;
                if (c->kind == 0)
                    continue;
                for (x = 0; x < nvar; x++)
                    if (vars[x].kind == c->kind && (c->kind == 1 ? vars[x].v == c->v : vars[x].imm == c->imm))
                        break;
                if (x < nvar)
                    continue;
                if (nvar == 3) {
                    ok = 0;
                    break;
                }
                vars[nvar++] = *c;
                nimm += c->kind == 2;
            }
            if (!ok || nimm > 1)
                continue;
            /* slots: the number (if any) in the middle, registers in the others */
            for (x = 0; x < 3; x++)
                slot[x] = -1;
            for (x = 0; x < nvar; x++)
                if (vars[x].kind == 2)
                    slot[1] = x;
            for (x = 0, pos = 0; x < nvar; x++) {
                if (vars[x].kind == 2)
                    continue;
                while (pos < 3 && (pos == 1 && nimm ? 1 : slot[pos] >= 0))
                    pos++;
                if (pos == 3) {
                    ok = 0;
                    break;
                }
                slot[pos++] = x;
            }
            if (!ok)
                continue;
            ta = l3_tab(&fs[0], vars, nvar, slot), tb = l3_tab(&fs[1], vars, nvar, slot), tc = l3_tab(&fs[2], vars, nvar, slot);
            tf = l3_eval(fl, ta, tb, tc);
            ta = t == 0 ? tf : l3_tab(&gs[0], vars, nvar, slot);
            tb = t == 1 ? tf : l3_tab(&gs[1], vars, nvar, slot);
            tc = t == 2 ? tf : l3_tab(&gs[2], vars, nvar, slot);
            h = l3_eval(gl, ta, tb, tc);
            {
                /* (the pair and the one compared on numbers: what does not agree is not made) */
                unsigned val[3], seed = 2463534242u, fv, gv, hv, sv[3];
                int trial;
                for (trial = 0; trial < 64 && ok; trial++) {
                    for (x = 0; x < 3; x++) {
                        seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5;
                        val[x] = x < nvar && vars[x].kind == 2 ? (unsigned)vars[x].imm : seed;
                    }
                    fv = l3_val(l3_srcval(&fs[0], vars, nvar, val), l3_srcval(&fs[1], vars, nvar, val), l3_srcval(&fs[2], vars, nvar, val), fl);
                    gv = l3_val(t == 0 ? fv : l3_srcval(&gs[0], vars, nvar, val), t == 1 ? fv : l3_srcval(&gs[1], vars, nvar, val),
                                t == 2 ? fv : l3_srcval(&gs[2], vars, nvar, val), gl);
                    for (x = 0; x < 3; x++)
                        sv[x] = slot[x] < 0 ? 0u : val[slot[x]];
                    hv = l3_val(sv[0], sv[1], sv[2], h);
                    if (gv != hv)
                        ok = 0;
                }
                if (!ok) {
                    if (getenv("PX_LOP3LOG"))
                        fprintf(stderr, "lop3: refused, the one does not compute the pair (tables %x, %x -> %x)\n", fl, gl, h);
                    continue;
                }
            }
            /* the new instruction */
            memset(&nw, 0, sizeof nw);
            nw.guard = -1, nw.label = g->label, nw.target = -1, nw.stmt = g->stmt;
            nw.op[0] = g->op[0];
            nw.nop = 1;
            strcpy(nw.text, "LOP3.LUT \1" "0");
            for (x = 0; x < 3; x++) {
                if (slot[x] < 0)
                    strcat(nw.text, ", RZ");
                else if (vars[slot[x]].kind == 2)
                    sprintf(nw.text + strlen(nw.text), ", 0x%lx", vars[slot[x]].imm);
                else {
                    sprintf(nw.text + strlen(nw.text), ", \1%d", nw.nop);
                    nw.op[nw.nop].v = vars[slot[x]].v;
                    nw.op[nw.nop].def = 0;
                    nw.op[nw.nop].half = 0;
                    nw.nop++;
                }
            }
            sprintf(nw.text + strlen(nw.text), ", 0x%x, !PT", h);
            *g = nw;
            f->text[0] = 0;
            f->nop = 0;
            if (f->label < 0)
                f->label = -1;
            n++;
            did = 1;
            /* (what g's variables were counted as is good enough for this round: f and its result are gone) */
            ndef[gs[t].v] = 0;
        }
        for (i = 0, k = 0; i < o->ni; i++)
            if (o->i[i].text[0] || o->i[i].label >= 0)
                { if (k != i) o->i[k] = o->i[i]; k++; }
        o->ni = k;
        if (!did)
            break;
    }
    if (getenv("PX_LOP3LOG"))
        fprintf(stderr, "lop3: %d pairs as one\n", n);
    free(nuse), free(ndef), free(dix);
}

/* An absolute value made by itself ("FADD a, -RZ, |x|") and read by a floating-point instruction that can take
   |...| on that operand is taken there: "FADD d, a, b" is "FADD d, |x|, b" (cl_fabs; PX_NOFABS, PX_FABSLOG). Each
   form is asked of px_asm; the FADD goes when nothing reads it any more. ptxas has none of the 32 of the loop of
   ultra's wgrad prep kernel. */
static void cl_fabs(struct px_mfunc *o)
{
    static const char *const ok[] = {"FADD", "FMUL", "FFMA", "FSETP", "FMNMX", 0};
    int nv = o->nv, i, k, n = 0, gone = 0, *ndef, *dix, *nuse, *fake, *keep = o->phys;
    if (getenv("PX_NOFABS"))
        return;
    ndef = (int *)calloc((size_t)nv + 1, sizeof(int));
    dix = (int *)calloc((size_t)nv + 1, sizeof(int));
    nuse = (int *)calloc((size_t)nv + 1, sizeof(int));
    fake = (int *)calloc((size_t)nv + 1, sizeof(int));
    for (i = 0; i < nv; i++)
        fake[i] = o->vkind[i] == PX_R_PRED ? i % 6 : 8 + 4 * (i % 58);
    for (i = 0; i < o->ni; i++) {
        const struct px_minsn *mi = &o->i[i];
        if (mi->guard >= 0 && mi->guard < nv)
            nuse[mi->guard]++;
        for (k = 0; k < mi->nop; k++)
            if (mi->op[k].v < nv) {
                if (mi->op[k].def)
                    ndef[mi->op[k].v]++, dix[mi->op[k].v] = i;
                else
                    nuse[mi->op[k].v]++;
            }
    }
    for (i = 0; i < o->ni; i++) {
        struct px_minsn *mi = &o->i[i];
        int q, j;
        for (q = 0; ok[q] && strncmp(mi->text, ok[q], strlen(ok[q])); q++)
            ;
        if (!ok[q])
            continue;
        for (k = 0; k < mi->nop; k++) {
            int a = mi->op[k].v, x, pos;
            const struct px_minsn *d;
            char *at, nt[PX_MTEXT + 8], line[PX_MTEXT + 80], tok[4];
            struct sass_insn si;
            const char *er;
            struct px_minsn m2;
            if (mi->op[k].def || mi->op[k].half || a >= nv || ndef[a] != 1 || o->vkind[a] != PX_R_F32)
                continue;
            d = &o->i[dix[a]];
            if (d->guard >= 0 || d->nop != 2 || (strcmp(d->text, "FADD.FTZ \1" "0, -RZ, |\1" "1|") && strcmp(d->text, "FADD \1" "0, -RZ, |\1" "1|")))
                continue;
            x = d->op[1].v;
            if (d->op[1].half || o->vkind[x] != PX_R_F32 || ndef[x] != 1 || dix[x] > i)
                continue;
            /* (x is not written between: one write, before) */
            for (j = dix[a] + 1; j < i; j++)
                if (o->i[j].label >= 0 || o->i[j].target >= 0)
                    break;
            if (j < i)
                continue;
            sprintf(tok, "\1%d", k);
            at = strstr(mi->text, tok);
            if (!at || (at > mi->text && at[-1] == '|'))
                continue;
            pos = (int)(at - mi->text);
            memcpy(nt, mi->text, (size_t)pos);
            nt[pos] = '|';
            memcpy(nt + pos + 1, at, 2);
            nt[pos + 3] = '|';
            strcpy(nt + pos + 4, at + 2);
            if (strlen(nt) >= PX_MTEXT)
                continue;
            m2 = *mi;
            strcpy(m2.text, nt);
            m2.op[k].v = x;
            o->phys = fake;
            px_mprint_phys(o, &m2, line);
            o->phys = keep;
            if (!px_asm(line, 0, &si, &er))
                continue;
            *mi = m2;
            nuse[a]--;
            nuse[x]++;
            n++;
            if (!nuse[a]) {
                o->i[dix[a]].text[0] = 0;
                o->i[dix[a]].nop = 0;
                gone++;
            }
        }
    }
    if (gone) {
        for (i = 0, k = 0; i < o->ni; i++)
            if (o->i[i].text[0] || o->i[i].label >= 0)
                { if (k != i) o->i[k] = o->i[i]; k++; }
        o->ni = k;
    }
    if (getenv("PX_FABSLOG"))
        fprintf(stderr, "fabs: %d operands take |x|, %d FADD go\n", n, gone);
    free(ndef), free(dix), free(nuse), free(fake);
}

/* The same computation again in a straight line is not made again (only with PX_LVN=1: in the corpus it
   took small kernels from 8 to 43 loads from the stack - a8cd9d44b3b91595 - even within 8 instructions): an instruction that only computes
   (plain()), without a guard, into one register of 32 bits that nothing else writes (not a predicate, nor a member
   of a pack), is the same as an earlier one up to PX_LVNMAX (200) before it in its block with the same text and the
   same registers when nothing between writes those - cl_gvn asks that each be written once in the whole function, so
   a loop's running offset keeps attention's bounds as two IADD3 of the same each (the row + 64 + the tile's offset)
   and two ISETP of those. PX_LVNLOG: how many. */
static void cl_lvn(struct px_mfunc *o)
{
    int ni = o->ni, nv = o->nv, i, j, k, n = 0, far = getenv("PX_LVNMAX") ? atoi(getenv("PX_LVNMAX")) : 200;
    int pfar = getenv("PX_LVNP") ? atoi(getenv("PX_LVNP")) : 0; /* (a predicate: only this near) */
    int *ndef, *rep;
    unsigned char *pk;
    if (!getenv("PX_LVN") || px_isel_safe || ni < 2)
        return;
    ndef = (int *)calloc((size_t)(nv + 1) * 2, sizeof(int));
    rep = ndef + nv + 1;
    pk = (unsigned char *)calloc((size_t)nv + 1, 1);
    for (i = 0; i < o->npack; i++) {
        pk[o->pack[i].g] = 1;
        for (k = 0; k < o->pack[i].n; k++)
            pk[o->pack[i].v[k]] = 1;
    }
    for (i = 0; i <= nv; i++)
        rep[i] = i;
    for (i = 0; i < ni; i++)
        for (k = 0; k < o->i[i].nop; k++)
            if (o->i[i].op[k].def) {
                ndef[o->i[i].op[k].v]++;
                if (o->i[i].op[k].half || o->i[i].op[k].def != 1 || o->i[i].guard >= 0)
                    ndef[o->i[i].op[k].v] += 2;
            }
#define LV_ONE(m_) ((m_)->guard < 0 && (m_)->label < 0 && (m_)->nop >= 1 && (m_)->op[0].def == 1 && !(m_)->op[0].half && \
                    ndef[(m_)->op[0].v] == 1 && !pk[(m_)->op[0].v] && (o->vkind[(m_)->op[0].v] != PX_R_PRED || pfar > 0) && strncmp((m_)->text, "MOV", 3) && plain(m_))
    for (i = 1; i < ni; i++) {
        struct px_minsn *mi = &o->i[i];
        int ok = LV_ONE(mi);
        for (k = 1; ok && k < mi->nop; k++)
            ok = !mi->op[k].def;
        if (!ok)
            continue;
        for (k = 1; k < mi->nop; k++)
            mi->op[k].v = rep[mi->op[k].v];
        for (j = i - 1; j >= 0 && j >= i - (o->vkind[mi->op[0].v] == PX_R_PRED ? pfar : far); j--) {
            struct px_minsn *mj = &o->i[j];
            int same, q, w = 0;
            if (o->i[j + 1].label >= 0 || mj->target >= 0 || !strcmp(mj->text, "EXIT"))
                break;
            if (!mj->text[0])
                continue;
            same = LV_ONE(mj) && mj->nop == mi->nop && !strcmp(mj->text, mi->text);
            for (k = 1; same && k < mi->nop; k++)
                same = !mj->op[k].def && rep[mj->op[k].v] == mi->op[k].v && mj->op[k].half == mi->op[k].half;
            if (same) {
                rep[mi->op[0].v] = mj->op[0].v;
                mi->text[0] = 0;
                mi->nop = 0;
                n++;
                break;
            }
            for (q = 0; q < mj->nop && !w; q++)
                if (mj->op[q].def)
                    for (k = 1; k < mi->nop && !w; k++)
                        w = mj->op[q].v == mi->op[k].v;
            if (w)
                break;
        }
    }
#undef LV_ONE
    if (n) {
        for (i = 0; i < ni; i++) {
            struct px_minsn *mi = &o->i[i];
            for (k = 0; k < mi->nop; k++)
                if (!mi->op[k].def)
                    mi->op[k].v = rep[mi->op[k].v];
            if (mi->guard >= 0)
                mi->guard = rep[mi->guard];
        }
        for (i = 0, k = 0; i < ni; i++)
            if (o->i[i].text[0] || o->i[i].label >= 0 || o->i[i].target >= 0)
                { if (k != i) o->i[k] = o->i[i]; k++; }
        o->ni = k;
    }
    if (getenv("PX_LVNLOG"))
        fprintf(stderr, "lvn: %d computations made again in a straight line are not\n", n);
    free(ndef);
    free(pk);
}

static void cl_rzprop(struct px_mfunc *o);
static void cl_widen(struct px_mfunc *o);
/* Loop invariants made again where they are read (ptxas's way): a value computed from constants alone - the kernel's
   parameters (LDC c[0x0][..]), the thread's and the block's indices (S2R), immediates - by a short chain of plain
   integer instructions, written once and read after a loop that begins behind its write, is computed again for
   those reads and does not stay alive through what lies between.
   - In a loop that holds many registers at once (PX_SINKP percent of what px_ra may name, 85; the estimate as
     sk_peak's), it is made again in each block that reads it, for the reads of the block up to PX_SINKW
     instructions further on (0: the whole block): dinovol's bf16 dconv (k7) kept 14 registers besides its 64
     accumulators alive around its loop, ptxas 4, and those are the load hoist's (cl_reorder). If the copies come
     to more than PX_SINKR percent of such a loop's instructions (4), as in front of the loop.
   - In another loop, once in front of it (only for a loop entered from the instruction before it alone): papyrus'
     mxf4 dconv is straight code with short loops at its end, and what is made again only there keeps 16 fewer
     registers through all of it: 124 for 140, two blocks on the multiprocessor for one, 6.2 ms for 10.3; its mx4
     store, a grid-stride loop of 288 instructions, was 9% slower with 53 copies in it.
   - Elsewhere, in each block that reads it, as in a heavy loop.
   A chain costs PX_SINKMAX instructions at most (3). PX_NOSINK; PX_SINKLOG (2: each copy). */
static int sk_ok(const struct px_mfunc *o, const struct px_minsn *mi)
{
    static const char *const ok[] = {"MOV", "LOP3", "IADD", "IADD3", "SHF", "IMAD", "LEA", "VIMNMX", "IABS", 0};
    char m[40];
    int k, n = 0;
    const char *p = mi->text;
    if (!*p || mi->guard >= 0 || mi->target >= 0 || mi->label >= 0 || mi->nop < 1 || mi->nop > 5 || strchr(p, '%') || mi->op[0].def != 1)
        return 0;
    for (k = 0; k < mi->nop; k++)
        if (o->vkind[mi->op[k].v] == PX_R_PRED || (k && mi->op[k].def))
            return 0;
    for (p = mi->text; (p = strstr(p, "UR")) != 0; p += 2)
        if (p[2] >= '0' && p[2] <= '9')
            return 0;
    p = mi->text;
    while (*p && *p != ' ' && *p != '.' && n < 39)
        m[n++] = *p++;
    m[n] = 0;
    if (!strcmp(m, "LDC"))
        return mi->nop == 1 && strstr(mi->text, ", c[0x0][0x") != 0 && !strchr(strstr(mi->text, "][") + 2, '\1');
    if (!strcmp(m, "S2R"))
        return mi->nop == 1 && (strstr(mi->text, "SR_TID.") || strstr(mi->text, "SR_CTAID.") || strstr(mi->text, "SR_CgaCtaId"));
    if (strchr(mi->text, '['))
        return 0;
    for (k = 0; ok[k]; k++)
        if (!strcmp(m, ok[k]))
            return 1;
    return 0;
}

struct sk {
    struct px_mfunc *o;
    int *di, *cost, *cv, *cpos, *cblk; /* (of each register: its write, the chain's cost; the copy at hand, where, for
                                          which block - or -2 - L: for all of loop L) */
    struct px_minsn *out;
    int n, cap, blk, scope, win, stmt, nadd, capv;
    unsigned char *pk;
};

static int sk_cost(struct sk *s, int v, int depth)
{
    const struct px_minsn *d;
    int c = 1, k;
    if (s->cost[v] != -2)
        return s->cost[v];
    s->cost[v] = 99;
    if (s->di[v] < 0 || s->pk[v] || depth > 6)
        return 99;
    d = &s->o->i[s->di[v]];
    if (!sk_ok(s->o, d) || d->op[0].v != v)
        return 99;
    for (k = 1; k < d->nop; k++) {
        c += sk_cost(s, d->op[k].v, depth + 1);
        if (c > 99)
            c = 99;
    }
    return s->cost[v] = c;
}

/* the copy of v for a read in block blk (scope -1) or in loop L (scope -2 - L) */
static int sk_get(struct sk *s, int v)
{
    struct px_minsn m;
    int k, t;
    if (s->cv[v] >= 0 && (s->scope < -1 ? s->cblk[v] == s->scope : s->cblk[v] == s->blk && (!s->win || s->n - s->cpos[v] <= s->win)))
        return s->cv[v];
    m = s->o->i[s->di[v]];
    for (k = 1; k < m.nop; k++)
        m.op[k].v = sk_get(s, m.op[k].v);
    m.label = -1;
    m.stmt = s->stmt;
    if (s->o->nv >= s->capv) {
        s->capv = 2 * s->capv + 64;
        s->o->vkind = (unsigned char *)realloc(s->o->vkind, (size_t)s->capv);
    }
    t = s->o->nv++;
    s->o->vkind[t] = s->o->vkind[v];
    m.op[0].v = t;
    if (s->n == s->cap) {
        s->cap *= 2;
        s->out = (struct px_minsn *)realloc(s->out, (size_t)s->cap * sizeof *s->out);
    }
    s->out[s->n++] = m;
    s->nadd++;
    if (getenv("PX_SINKLOG") && atoi(getenv("PX_SINKLOG")) > 1) {
        char b[PX_MTEXT + 80];
        px_mprint(s->o, &m, b);
        fprintf(stderr, "sink: at %d (%s %d) v%d: %s\n", s->n, s->scope < -1 ? "loop" : "block", s->scope < -1 ? -2 - s->scope : s->blk, v, b);
    }
    s->cv[v] = t, s->cpos[v] = s->n, s->cblk[v] = s->scope < -1 ? s->scope : s->blk;
    return t;
}

/* first and last place each register is named, the last through the end of a loop where it lives around it (see
   cl_sinkinv): fo[v] the first (-2 - i: first named at i by a read; -1: not named), lo[v] the last */
static void sk_span(const struct px_mfunc *o, const struct px_minsn *in, int ni, int nv, const int *lab, int *fo, int *lo)
{
    int i, j, k;
    for (j = 0; j < nv; j++)
        fo[j] = -1, lo[j] = -1;
    for (i = 0; i < ni; i++)
        for (k = 0; k < in[i].nop; k++) {
            int v = in[i].op[k].v;
            if (fo[v] == -1)
                fo[v] = in[i].op[k].def ? i : -2 - i;
            lo[v] = i;
        }
    for (i = 0; i < ni; i++) {
        int t = in[i].target, h = t >= 0 && t < o->nlab ? lab[t] : -1;
        if (h < 0 || h > i || !strncmp(in[i].text, "BSSY", 4))
            continue;
        for (j = 0; j < nv; j++) {
            int f0 = fo[j] < -1 ? -2 - fo[j] : fo[j];
            if (fo[j] == -1 || lo[j] < h || f0 > i)
                continue;
            if ((f0 < h || fo[j] < -1) && lo[j] < i)
                lo[j] = i;
        }
    }
}

/* the most 32-bit units alive at once in [a, b] (whole function: 0, ni - 1) */
static int sk_peak(const struct px_mfunc *o, const struct px_minsn *in, int ni, int nv, int a, int b)
{
    int *fo = (int *)malloc((size_t)(2 * nv + 2) * sizeof(int)), *lo = fo + nv + 1, *dlt = (int *)calloc((size_t)ni + 2, sizeof(int));
    int *lab = (int *)malloc((size_t)(o->nlab + 1) * sizeof(int)), i, j, mx = 0, cur = 0;
    for (j = 0; j < o->nlab; j++)
        lab[j] = -1;
    for (i = 0; i < ni; i++)
        if (in[i].label >= 0 && in[i].label < o->nlab)
            lab[in[i].label] = i;
    sk_span(o, in, ni, nv, lab, fo, lo);
    for (j = 0; j < nv; j++) {
        int f0 = fo[j] < -1 ? -2 - fo[j] : fo[j];
        if (fo[j] == -1 || o->vkind[j] == PX_R_PRED)
            continue;
        dlt[f0] += cl_width(o->vkind[j]);
        dlt[lo[j] + 1] -= cl_width(o->vkind[j]);
    }
    for (i = 0; i <= b && i < ni; i++) {
        cur += dlt[i];
        if (i >= a && cur > mx)
            mx = cur;
    }
    free(fo);
    free(dlt);
    free(lab);
    return mx;
}

static void cl_sinkinv(struct px_mfunc *o)
{
    int ni = o->ni, nv = o->nv, i, j, k, nl = 0, blk, att, *lab, *nd, *from, *lh, *le, *outer, *inner, *mode, *cnt, *pre, *npre, *prev;
    int maxc = getenv("PX_SINKMAX") ? atoi(getenv("PX_SINKMAX")) : 3, pct = getenv("PX_SINKP") ? atoi(getenv("PX_SINKP")) : 85;
    int rat = getenv("PX_SINKR") ? atoi(getenv("PX_SINKR")) : 4, lim, log = getenv("PX_SINKLOG") != 0, npairs = 0;
    struct sk s;
    if (getenv("PX_NOSINK") || px_isel_nosink || ni < 8)
        return;
    lab = (int *)malloc((size_t)(o->nlab + 1) * sizeof(int));
    for (j = 0; j < o->nlab; j++)
        lab[j] = -1;
    for (i = 0; i < ni; i++)
        if (o->i[i].label >= 0 && o->i[i].label < o->nlab)
            lab[o->i[i].label] = i;
    lh = (int *)malloc((size_t)(7 * ni + 8) * sizeof(int));
    le = lh + ni + 1;
    outer = le + ni + 1;
    inner = outer + ni + 1;
    mode = inner + ni + 1; /* (of each loop: 0 copies in it, 1 in front of it, 2 none) */
    cnt = mode + ni + 1;
    npre = cnt + ni + 1;
    for (i = 0; i < ni; i++) {
        int t = o->i[i].target, h = t >= 0 && t < o->nlab ? lab[t] : -1;
        outer[i] = inner[i] = -1;
        if (h >= 0 && h <= i && strncmp(o->i[i].text, "BSSY", 4))
            lh[nl] = h, le[nl++] = i;
    }
    if (!nl) {
        free(lab);
        free(lh);
        return;
    }
    for (k = 0; k < nl; k++)
        for (i = lh[k]; i <= le[k]; i++) {
            if (inner[i] < 0 || le[inner[i]] - lh[inner[i]] > le[k] - lh[k])
                inner[i] = k;
            if (outer[i] < 0 || le[outer[i]] - lh[outer[i]] < le[k] - lh[k])
                outer[i] = k;
        }
    lim = px_ra_limit(o->f);
    for (k = 0; k < nl; k++) {
        int pk = sk_peak(o, o->i, ni, nv, lh[k], le[k]), entry = 1, t;
        /* (entered only from the instruction in front of it: no branch from outside it into it - to its head, or
           to a block laid out inside it, as a trampoline "L: bra L2" of the front end's is - and that instruction
           goes on to it) */
        for (i = 0; i < ni && entry; i++)
            if ((i < lh[k] || i > le[k]) && (t = o->i[i].target) >= 0 && t < o->nlab && lab[t] >= lh[k] && lab[t] <= le[k])
                entry = 0;
        if (lh[k] == 0 || (o->i[lh[k] - 1].target >= 0 && o->i[lh[k] - 1].guard < 0 && !o->i[lh[k] - 1].fall) || !strcmp(o->i[lh[k] - 1].text, "EXIT"))
            entry = 0;
        mode[k] = 100 * pk >= pct * lim ? 0 : entry ? 1 : 2;
        if (outer[lh[k]] != k && mode[k] == 1)
            mode[k] = 2; /* (in front of an outermost loop only) */
        if (mode[k] == 1 && !entry)
            mode[k] = 2;
        npre[k] = entry; /* (whether it may fall back to copies in front) */
        if (log)
            fprintf(stderr, "sink: loop %d..%d (%d): at most %d units alive, limit %d: %s\n", lh[k], le[k], le[k] - lh[k] + 1, pk, lim,
                    mode[k] == 0 ? "copies in it" : mode[k] == 1 ? "copies in front" : "none");
    }
    memset(&s, 0, sizeof s);
    s.o = o;
    s.di = (int *)malloc((size_t)(6 * nv + 6) * sizeof(int));
    s.cost = s.di + nv + 1;
    s.cv = s.cost + nv + 1;
    s.cpos = s.cv + nv + 1;
    s.cblk = s.cpos + nv + 1;
    nd = s.cblk + nv + 1;
    s.pk = (unsigned char *)calloc((size_t)nv + 1, 1);
    for (i = 0; i < o->npack; i++) {
        s.pk[o->pack[i].g] = 1;
        for (k = 0; k < o->pack[i].n; k++)
            s.pk[o->pack[i].v[k]] = 1;
    }
    for (j = 0; j < nv; j++)
        s.di[j] = -1, s.cost[j] = -2, nd[j] = 0;
    for (i = 0; i < ni; i++)
        for (k = 0; k < o->i[i].nop; k++)
            if (o->i[i].op[k].def) {
                int v = o->i[i].op[k].v;
                s.di[v] = nd[v]++ ? -1 : i;
            }
    for (j = 0; j < nv; j++)
        if (nd[j] != 1)
            s.di[j] = -1;
    /* from[v]: the reads at or after it are made again - the first loop head behind its write */
    from = (int *)malloc((size_t)(nv + 1) * sizeof(int));
    for (j = 0; j < nv; j++) {
        from[j] = -1;
        if (s.di[j] < 0 || o->vkind[j] == PX_R_PRED || sk_cost(&s, j, 0) > maxc)
            continue;
        for (k = 0; k < nl; k++)
            if (lh[k] > s.di[j] && (from[j] < 0 || lh[k] < from[j]))
                from[j] = lh[k];
    }
    /* what each loop copied in front of it needs there: pairs (loop, register) in pre, of each loop npre's list */
    pre = (int *)malloc((size_t)(2 * ni + 2) * sizeof(int));
    prev = (int *)malloc((size_t)(nv + 1) * sizeof(int));
    s.cap = ni + 64;
    s.out = (struct px_minsn *)malloc((size_t)s.cap * sizeof *s.out);
    s.win = getenv("PX_SINKW") ? atoi(getenv("PX_SINKW")) : 0;
    s.capv = nv + ni / 8 + 64;
    o->vkind = (unsigned char *)realloc(o->vkind, (size_t)s.capv);
    for (att = 0; att < 4; att++) {
        int more = 0, np = 0, q;
        /* (a read's loop: the outermost one that holds it, if that is copied in front, else the innermost) */
        for (j = 0; j < nv; j++)
            prev[j] = -1;
        for (i = 0; i < ni; i++) {
            int L = outer[i];
            if (L < 0 || mode[L] != 1)
                continue;
            for (k = 0; k < o->i[i].nop; k++) {
                int v = o->i[i].op[k].v;
                if (o->i[i].op[k].def || v >= nv || from[v] < 0 || lh[L] < from[v] || prev[v] == L || np >= ni)
                    continue;
                prev[v] = L;
                pre[2 * np] = L, pre[2 * np + 1] = v;
                np++;
            }
        }
        for (k = 0; k < nl; k++)
            cnt[k] = 0;
        s.n = 0, s.nadd = 0, blk = 0;
        o->nv = nv;
        for (j = 0; j < nv; j++)
            s.cv[j] = -1;
        for (i = 0, q = 0; i < ni; i++) {
            struct px_minsn mi = o->i[i];
            int n0 = s.n, L = outer[i], M;
            if (i && (mi.label >= 0 || o->i[i - 1].target >= 0 || !strcmp(o->i[i - 1].text, "EXIT")))
                blk++;
            s.stmt = mi.stmt;
            /* (in front of a loop's head: its copies, in the block before it) */
            if (L >= 0 && lh[L] == i && mode[L] == 1) {
                s.scope = -2 - L;
                s.blk = blk - 1;
                for (q = 0; q < np; q++)
                    if (pre[2 * q] == L)
                        (void)sk_get(&s, pre[2 * q + 1]);
            }
            M = L >= 0 && mode[L] == 1 ? L : inner[i];
            s.scope = M >= 0 && mode[M] == 1 ? -2 - M : -1;
            s.blk = blk;
            n0 = s.n;
            for (k = 0; k < mi.nop && (M < 0 || mode[M] != 2); k++) {
                int v = mi.op[k].v;
                if (mi.op[k].def || v >= nv || from[v] < 0 || i < from[v] || (s.scope < -1 && lh[M] < from[v]))
                    continue;
                mi.op[k].v = sk_get(&s, v);
            }
            if (inner[i] >= 0)
                cnt[inner[i]] += s.n - n0;
            if (s.n > n0 && mi.label >= 0) {
                s.out[n0].label = mi.label;
                mi.label = -1;
            }
            if (s.n == s.cap) {
                s.cap *= 2;
                s.out = (struct px_minsn *)realloc(s.out, (size_t)s.cap * sizeof *s.out);
            }
            s.out[s.n++] = mi;
        }
        for (k = 0; k < nl; k++)
            if (mode[k] == 0 && 100 * cnt[k] > rat * (le[k] - lh[k] + 1)) {
                mode[k] = npre[k] && outer[lh[k]] == k ? 1 : 2, more = 1;
                if (log)
                    fprintf(stderr, "sink: loop %d..%d: %d copies in it, %s\n", lh[k], le[k], cnt[k], mode[k] == 1 ? "in front" : "none");
            }
        npairs = np;
        if (!more)
            break;
    }
    if (log) {
        int nval = 0, p0 = sk_peak(o, o->i, ni, nv, 0, ni - 1), p1 = sk_peak(o, s.out, s.n, o->nv, 0, s.n - 1);
        for (j = 0; j < nv; j++)
            nval += from[j] >= 0;
        fprintf(stderr, "sink: %d loops, %d values, %d in front of loops, %d instructions made again (%d -> %d); peak estimate %d -> %d\n", nl, nval,
                npairs, s.nadd, ni, s.n, p0, p1);
    }
    px_isel_sunk += s.nadd;
    free(o->i);
    o->i = s.out;
    o->ni = s.n;
    /* (what the reads no longer need goes: a parameter's load in front of the loop, and its chain) */
    {
        int *nu = (int *)calloc((size_t)o->nv + 1, sizeof(int)), again = 1, ndead = 0;
        for (i = 0; i < o->ni; i++) {
            if (o->i[i].guard >= 0)
                nu[o->i[i].guard]++;
            for (k = 0; k < o->i[i].nop; k++)
                if (!o->i[i].op[k].def)
                    nu[o->i[i].op[k].v]++;
        }
        while (again) {
            again = 0;
            for (i = 0; i < o->ni; i++) {
                struct px_minsn *mi = &o->i[i];
                int v = mi->nop ? mi->op[0].v : -1;
                if (!mi->text[0] || v < 0 || v >= nv || from[v] < 0 || nu[v] || !mi->op[0].def)
                    continue;
                for (k = 1; k < mi->nop; k++)
                    nu[mi->op[k].v]--;
                mi->text[0] = 0;
                mi->nop = 0;
                again = 1;
                ndead++;
            }
        }
        for (i = j = 0; i < o->ni; i++)
            if (o->i[i].text[0] || o->i[i].label >= 0)
                { if (j != i) o->i[j] = o->i[i]; j++; }
        o->ni = j;
        if (log)
            fprintf(stderr, "sink: %d writes no longer read went\n", ndead);
        free(nu);
    }
    free(s.di);
    free(s.pk);
    free(from);
    free(pre);
    free(prev);
    free(lab);
    free(lh);
}

/* Two 32-bit additions in a row, the first one's sum read by the second alone - "IADD x, a, b; ...; IADD y, x, c" in
   one straight line, a and b not written again between - are one IADD3 y, a, b, c (ptxas's form: one instruction
   and one latency for two); numbers among the three are added together (IADD y, a, i + j). nwc's winding attention
   backward had 1060 IADD and no IADD3 (ptxas 316 and 180). PX_NOIADD3; PX_IADD3LOG (2: each). */
struct ia_term {
    int k;    /* the operand (-1: a number) */
    int neg;  /* subtracted */
    long imm; /* the number */
};

/* the two terms of "IADD \10, A, B" (A, B: \1k, -\1k, RZ, a number), 1; else 0 */
static int ia_parse(const struct px_minsn *mi, struct ia_term t[2])
{
    const char *p = mi->text;
    int n;
    if (strncmp(p, "IADD \1" "0, ", 9) || mi->nop < 1 || mi->nop > 3 || mi->guard >= 0 || mi->label >= 0 || mi->target >= 0 || mi->op[0].def != 1 ||
        mi->op[0].half)
        return 0;
    p += 9;
    for (n = 0; n < 2; n++) {
        t[n].neg = 0, t[n].k = -1, t[n].imm = 0;
        if (*p == '-')
            t[n].neg = 1, p++;
        if (p[0] == '\1' && p[1] >= '1' && p[1] <= '2' && p[1] - '0' < mi->nop)
            t[n].k = p[1] - '0', p += 2;
        else if (!strncmp(p, "RZ", 2))
            p += 2;
        else if (!strncmp(p, "0x", 2)) {
            char *e;
            t[n].imm = (long)strtoul(p, &e, 16);
            if (e == p + 2)
                return 0;
            p = e;
        } else
            return 0;
        if (n == 0) {
            if (strncmp(p, ", ", 2))
                return 0;
            p += 2;
        }
    }
    return !*p;
}

static void cl_iadd3(struct px_mfunc *o)
{
    int ni = o->ni, nv = o->nv, i, j, k, n = 0, *nrd, *ndf, *at, *last, span = getenv("PX_IADD3W") ? atoi(getenv("PX_IADD3W")) : 4;
    if (getenv("PX_NOIADD3") || px_isel_safe || ni < 2)
        return;
    nrd = (int *)calloc((size_t)(4 * nv + 4), sizeof(int));
    ndf = nrd + nv + 1, at = ndf + nv + 1, last = at + nv + 1;
    for (i = 0; i < ni; i++) {
        const struct px_minsn *mi = &o->i[i];
        if (mi->guard >= 0)
            nrd[mi->guard]++;
        for (k = 0; k < mi->nop; k++)
            if (mi->op[k].def)
                ndf[mi->op[k].v]++, at[mi->op[k].v] = i;
            else
                nrd[mi->op[k].v]++, last[mi->op[k].v] = i;
    }
    for (i = 1; i < ni; i++) {
        struct px_minsn *y = &o->i[i], *d = 0;
        struct ia_term ty[2], td[2], r[3];
        int xs, x = -1, ok = 1, nr = 0, nneg = 0, rv[3], m;
        long imm = 0;
        char txt[PX_MTEXT], *p = txt;
        if (!ia_parse(y, ty) || o->vkind[y->op[0].v] != PX_R_B32)
            continue;
        /* (the term that is a sum: read once, written once, by an IADD before in the same straight line) */
        for (xs = 0; xs < 2; xs++) {
            if (ty[xs].k < 0 || ty[xs].neg)
                continue;
            x = y->op[ty[xs].k].v;
            if (y->op[ty[xs].k].half || o->vkind[x] != PX_R_B32 || nrd[x] != 1 || ndf[x] != 1 || at[x] >= i)
                continue;
            d = &o->i[at[x]];
            if (ia_parse(d, td) && d->op[0].v == x)
                break;
        }
        if (xs == 2)
            continue;
        for (j = at[x] + 1; j <= i && ok; j++) {
            if (o->i[j].label >= 0 || o->i[j - 1].target >= 0 || !strcmp(o->i[j - 1].text, "EXIT"))
                ok = 0;
            for (k = 0; j < i && k < o->i[j].nop && ok; k++)
                if (o->i[j].op[k].def)
                    for (m = 0; m < 2; m++)
                        if (td[m].k >= 0 && o->i[j].op[k].v == d->op[td[m].k].v)
                            ok = 0;
        }
        /* (the three terms: registers in r, numbers summed) */
        for (m = 0; m < 3 && ok; m++) {
            const struct px_minsn *s = m < 2 ? d : y;
            struct ia_term t = m < 2 ? td[m] : ty[1 - xs];
            if (t.k < 0) {
                imm += t.neg ? -t.imm : t.imm;
                continue;
            }
            if (s->op[t.k].half || o->vkind[s->op[t.k].v] != PX_R_B32)
                ok = 0;
            rv[nr] = s->op[t.k].v;
            nneg += t.neg;
            r[nr++] = t;
        }
        imm = (long)(int)(unsigned)(unsigned long)imm;
        if (!ok || !nr)
            continue;
        /* (no register kept longer than the sum was, beyond PX_IADD3W instructions (4): two of d's that die there
           would live on to y, where one did) */
        {
            int die = 0;
            for (m = 0; m < 2; m++)
                if (td[m].k >= 0 && last[d->op[td[m].k].v] == at[x] && (m == 0 || td[1].k < 0 || d->op[td[1].k].v != d->op[td[0].k].v))
                    die++;
            if (die > 1 && i - at[x] > span)
                continue;
        }
        if (nr + (imm != 0) <= 2) {
            /* (IADD: a register first, not two subtracted, nor one alone subtracted with no number) */
            if (nneg > 1 || (nr == 1 && r[0].neg && !imm))
                continue;
            if (nr == 2 && r[0].neg) {
                struct ia_term t = r[0];
                int v = rv[0];
                r[0] = r[1], rv[0] = rv[1], r[1] = t, rv[1] = v;
            }
            p += sprintf(p, "IADD \1" "0, %s\1" "1", r[0].neg ? "-" : "");
            if (nr == 2)
                p += sprintf(p, ", %s\1" "2", r[1].neg ? "-" : "");
            else
                p += sprintf(p, ", 0x%lx", (unsigned long)(unsigned)imm);
        } else if (nr == 3)
            p += sprintf(p, "IADD3 \1" "0, PT, PT, %s\1" "1, %s\1" "2, %s\1" "3", r[0].neg ? "-" : "", r[1].neg ? "-" : "", r[2].neg ? "-" : "");
        else
            p += sprintf(p, "IADD3 \1" "0, PT, PT, %s\1" "1, 0x%lx, %s\1" "2", r[0].neg ? "-" : "", (unsigned long)(unsigned)imm, r[1].neg ? "-" : "");
        strcpy(y->text, txt);
        y->nop = 1 + nr;
        for (k = 0; k < nr; k++)
            y->op[1 + k].v = rv[k], y->op[1 + k].def = 0, y->op[1 + k].half = 0, last[rv[k]] = last[rv[k]] > i ? last[rv[k]] : i;
        d->text[0] = 0;
        d->nop = 0;
        nrd[x] = 0;
        n++;
        if (getenv("PX_IADD3LOG") && atoi(getenv("PX_IADD3LOG")) > 1) {
            char b[PX_MTEXT + 80];
            px_mprint(o, y, b);
            fprintf(stderr, "iadd3: %s\n", b);
        }
    }
    if (n) {
        for (i = j = 0; i < ni; i++)
            if (o->i[i].text[0] || o->i[i].label >= 0 || o->i[i].target >= 0)
                { if (j != i) o->i[j] = o->i[i]; j++; }
        o->ni = j;
    }
    if (getenv("PX_IADD3LOG"))
        fprintf(stderr, "iadd3: %d pairs of additions are one\n", n);
    free(nrd);
}

/* What follows cleanup's steps: the order (cl_reorder, the only step that px_isel_nols, px_isel_lsrmax, px_isel_loopm0
   and px_isel_schedv change) and what is done again after it. */
static void cleanup_tail(struct px_mfunc *o, struct cl *c)
{
    cl_reorder(o, c);
    free(c->ub);
    cl_layout(o); /* (again: for what the steps between have left) */
    cl_coalesce(o);
    cl_cp64(o);
    cl_packcp(o); /* (again: the copies cl_gvn's work leaves are there now) */
    cl_brnext(o); /* (again: an arm the rounds emptied) */
}

/* The function as cleanup leaves it before the order (pre_save), kept while px_isel_keep is on: px_compile selects a
   kernel in order 3 and in the list order, and both are the same up to cl_reorder - the second takes a copy of the
   first and goes on from there (px_isel's selection and cleanup were two thirds of own SASS's time, twice per kernel;
   the code as before). Kept for the module, function and switches it was made with (pre_flags). */
#define PRE_NFL 11
static struct {
    struct px_mfunc *o;
    int *ub, nu, w;
    const struct px_module *m;
    const struct px_func *f;
    int fl[PRE_NFL];
} pre;
static int pre_depth;
static void pre_flags(int *v, const struct px_func *f)
{
    v[0] = px_isel_nopweb, v[1] = px_isel_noweb, v[2] = px_isel_noldhoist, v[3] = px_isel_nopack, v[4] = px_isel_safe;
    v[5] = px_isel_reach, v[6] = px_isel_nocoal, v[7] = px_env_gen, v[8] = sass_sm;
    /* (cl_sinkinv, before the order, asks px_ra_limit, which reads these two: px_compile1c tries without
       .minnctapersm, and px_cc's tries set a limit of their own) */
    v[9] = f->minnctapersm ? px_ra_nomincta : 0, v[10] = getenv("PX_LS_TIGHT") ? px_ra_maxreg : 0;
}
static struct px_mfunc *mf_dup(const struct px_mfunc *a)
{
    struct px_mfunc *o = (struct px_mfunc *)malloc(sizeof *o);
    *o = *a;
    o->i = (struct px_minsn *)malloc(((size_t)a->ni + 16) * sizeof *o->i);
    memcpy(o->i, a->i, (size_t)a->ni * sizeof *o->i);
    o->vkind = (unsigned char *)calloc((size_t)a->nv + 16, 1);
    memcpy(o->vkind, a->vkind, (size_t)a->nv);
    o->pack = 0;
    if (a->pack) {
        o->pack = (struct px_pack *)malloc(((size_t)a->npack + 1) * sizeof *o->pack);
        memcpy(o->pack, a->pack, (size_t)a->npack * sizeof *o->pack);
    }
    o->phys = 0;
    if (a->phys) {
        o->phys = (int *)malloc(((size_t)a->nv + 16) * sizeof(int));
        memcpy(o->phys, a->phys, (size_t)a->nv * sizeof(int));
    }
    return o;
}
static void pre_drop(void)
{
    if (pre.o)
        px_mfree(pre.o);
    free(pre.ub);
    memset(&pre, 0, sizeof pre);
}
void px_isel_keep(int on)
{
    pre_depth += on ? 1 : -1;
    if (pre_depth <= 0) {
        pre_depth = 0;
        pre_drop();
    }
}
static const struct px_module *pre_m;
static void pre_save(const struct px_mfunc *o, const struct cl *c)
{
    if (!pre_depth || getenv("PX_NOPRE"))
        return;
    pre_drop();
    pre.o = mf_dup(o);
    pre.ub = (int *)malloc(((size_t)o->nv + 1) * sizeof(int));
    memcpy(pre.ub, c->ub, ((size_t)o->nv + 1) * sizeof(int));
    pre.nu = c->nu, pre.w = c->w;
    pre.m = pre_m;
    pre.f = o->f;
    pre_flags(pre.fl, o->f);
}
static struct px_mfunc *pre_take(const struct px_module *m, const struct px_func *f)
{
    int fl[PRE_NFL];
    struct px_mfunc *o;
    struct cl c;
    if (!pre_depth || !pre.o || pre.m != m || pre.f != f)
        return 0;
    pre_flags(fl, f);
    if (memcmp(fl, pre.fl, sizeof fl))
        return 0;
    o = mf_dup(pre.o);
    c.o = o;
    c.ub = (int *)malloc(((size_t)o->nv + 1) * sizeof(int));
    memcpy(c.ub, pre.ub, ((size_t)o->nv + 1) * sizeof(int));
    c.nu = pre.nu, c.w = pre.w;
    cleanup_tail(o, &c);
    return o;
}

static void cleanup(struct px_mfunc *o)
{
    int navmax = getenv("PX_CSEWIN") ? atoi(getenv("PX_CSEWIN")) : 200;
    struct cl c;
    int ni = o->ni, nb = 0, i, j, k, b, round, w, ch;
    int *blk, *first, *last, *lab2blk, *cp, *act, nact = 0, *refs;
    unsigned *in, *out, *live;
    unsigned char *gone;
    signed char *plc = 0; /* plain() of each instruction in the liveness rounds, -1 not yet asked */
    if (getenv("PX_NOOPT") || ni < 2)
        return;
    if (navmax > CL_NAV)
        navmax = CL_NAV;
    if (navmax < 2)
        navmax = 2;
    cl_addr(o);
    cl_ldsvec(o);
    cl_dse(o);
    cl_frame2reg(o);
    cl_stlfwd(o);
    cl_dse(o);
    cl_ldlcse(o);
    cl_ldscse(o);
    cl_ldgcse(o);
    ni = o->ni;
    if (ni < 2)
        return;
    cl_unroll(o);
    cl_unroll4(o);
    cl_dse(o);
    cl_ldlcse(o);
    cl_ldscse(o);
    cl_ldgcse(o);
    cl_web(o);
    cl_narrow(o);
    cl_cimm(o);
    cl_licm(o);
    cl_order(o);
    cl_layout(o);
    cl_pweb(o);
    cl_gvn(o);
    cl_shortc(o);
    cl_predsplit(o);
    ni = o->ni;
    /* A branch on a condition over a branch ("if p goto A; goto B; A:") is one branch on the opposite
       condition, and a label no branch names is none: the blocks are longer for what follows. */
    {
        int n2 = 0;
        refs = (int *)calloc((size_t)o->nlab + 1, sizeof(int));
        for (i = 0; i + 2 < ni; i++) {
            struct px_minsn *a = &o->i[i], *bb = &o->i[i + 1];
            if (strcmp(a->text, "BRA") || a->guard < 0 || a->target < 0 || a->fall || strcmp(bb->text, "BRA") || bb->guard >= 0 || bb->target < 0 ||
                bb->fall || bb->label >= 0)
                continue;
            for (j = i + 2; j < ni && o->i[j].label != a->target && !o->i[j].text[0] && o->i[j].target < 0; j++)
                ;
            if (j < ni && o->i[j].label == a->target) {
                a->gneg = (unsigned char)!a->gneg;
                a->target = bb->target;
                bb->text[0] = 0;
                bb->target = -1;
                bb->label = -2; /* (goes, below) */
            }
        }
        cl_brnext(o);
        ni = o->ni;
        for (i = 0; i < ni; i++)
            if (o->i[i].target >= 0 && o->i[i].target < o->nlab)
                refs[o->i[i].target]++;
        for (i = 0; i < ni; i++) {
            struct px_minsn *a = &o->i[i];
            if (a->label >= 0 && a->label < o->nlab && !refs[a->label] && i)
                a->label = -1;
            if (a->label == -2 || (!a->text[0] && a->label < 0 && a->target < 0 && i)) {
                continue;
            }
            /* (not onto itself: an instruction is large, and most stay where they are) */
            if (n2 != i)
                o->i[n2] = *a;
            n2++;
        }
        for (i = 0; i < n2; i++)
            if (o->i[i].label == -2)
                o->i[i].label = -1;
        o->ni = ni = n2;
    }
    cl_fold(o);
    gone = (unsigned char *)calloc((size_t)ni + 1, 1);
    c.o = o;
    c.ub = (int *)malloc((size_t)(o->nv + 1) * sizeof(int));
    c.nu = 0;
    for (i = 0; i < o->nv; i++) {
        c.ub[i] = c.nu;
        c.nu += cl_width(o->vkind[i]);
    }
    c.w = w = (c.nu + 31) / 32 + 1;
    blk = (int *)malloc((size_t)(ni + 1) * sizeof(int));
    cp = (int *)malloc((size_t)(2 * c.nu + 2) * sizeof(int));
    act = cp + c.nu + 1;
    for (i = 0; i < c.nu; i++)
        cp[i] = -1;
    for (i = 0; i < ni; i++) {
        if (i && (o->i[i].label >= 0 || o->i[i - 1].target >= 0 || !strcmp(o->i[i - 1].text, "EXIT")))
            nb++;
        blk[i] = nb;
    }
    nb++;
    /* copies and repeats, block by block */
    {
        int av[CL_NAV], nav = 0; /* (the instructions of the block that may be repeated, the latest ones) */
        unsigned long am[CL_NAV]; /* (of each: a bit for each unit it names, the unit's number modulo 64) */
        for (i = 0; i < ni; i++) {
            struct px_minsn *mi = &o->i[i];
            int pl = plain(mi);
            if (!i || blk[i] != blk[i - 1]) {
                for (j = 0; j < nact; j++)
                    cp[act[j]] = -1;
                nact = 0;
                nav = 0;
            }
            /* reads: through the copies */
            if (pl)
                for (k = 0; k < mi->nop; k++)
                    if (!mi->op[k].def && o->vkind[mi->op[k].v] != PX_R_PRED) {
                        int u = cl_unit(&c, &mi->op[k]), src = cp[u];
                        if (src >= 0) {
                            int v = 0, lo = 0, hi = o->nv - 1;
                            while (lo <= hi) { /* (the register a unit is of) */
                                int mid = (lo + hi) / 2;
                                if (c.ub[mid] <= src) {
                                    v = mid;
                                    lo = mid + 1;
                                } else
                                    hi = mid - 1;
                            }
                            mi->op[k].v = v;
                            mi->op[k].half = (unsigned char)(src - c.ub[v]);
                        }
                    }
            /* a repeat of an earlier instruction of the block */
            if (pl && mi->guard < 0 && mi->nop >= 1 && mi->op[0].def && strncmp(mi->text, "MOV \1" "0, \1", 9)) {
                int ok = 1, hit = -1;
                for (k = 1; k < mi->nop; k++)
                    if (mi->op[k].def)
                        ok = 0;
                for (j = nav; ok && j-- > 0 && hit < 0;) {
                    const struct px_minsn *a = &o->i[av[j]];
                    if (a->nop == mi->nop) {
                        /* (the operands first: they differ far more often than the texts) */
                        for (k = 1; k < mi->nop && a->op[k].v == mi->op[k].v && a->op[k].half == mi->op[k].half; k++)
                            ;
                        if (k == mi->nop && !strcmp(a->text, mi->text))
                            hit = av[j];
                    }
                }
                /* (a condition: only into the same predicate again, and then it goes) */
                if (hit >= 0 && o->vkind[mi->op[0].v] == PX_R_PRED) {
                    if (o->i[hit].op[0].v == mi->op[0].v && mi->target < 0) {
                        gone[i] = 1;
                        mi->text[0] = 0;
                        mi->nop = 0;
                        continue;
                    }
                    hit = -1;
                }
                if (hit >= 0) {
                    mi->op[1] = o->i[hit].op[0];
                    mi->op[1].def = 0;
                    mi->nop = 2;
                    strcpy(mi->text, "MOV \1" "0, \1" "1");
                }
            }
            /* writes: the copies and the repeatable instructions that named what is written are no more */
            for (k = 0; k < mi->nop; k++)
                if (mi->op[k].def) {
                    int u0, n, use, def, u, x;
                    cl_op(&c, mi, pl, k, &u0, &n, &use, &def);
                    for (u = u0; u < u0 + n; u++) {
                        for (j = 0; j < nact;) {
                            if (act[j] == u || cp[act[j]] == u) {
                                cp[act[j]] = -1;
                                act[j] = act[--nact];
                            } else
                                j++;
                        }
                        for (j = 0; j < nav;) {
                            const struct px_minsn *a = &o->i[av[j]];
                            int gone = 0;
                            if (am[j] >> (u & 63) & 1)
                                for (x = 0; x < a->nop; x++)
                                    if (cl_unit(&c, &a->op[x]) == u)
                                        gone = 1;
                            if (gone) {
                                memmove(av + j, av + j + 1, (size_t)(nav - j - 1) * sizeof(int));
                                memmove(am + j, am + j + 1, (size_t)(nav - j - 1) * sizeof *am);
                                nav--;
                            } else
                                j++;
                        }
                    }
                }
            if (pl && mi->guard < 0 && mi->nop == 2 && !strcmp(mi->text, "MOV \1" "0, \1" "1") && mi->op[0].def && !mi->op[1].def &&
                o->vkind[mi->op[0].v] != PX_R_PRED && o->vkind[mi->op[1].v] != PX_R_PRED) {
                int d = cl_unit(&c, &mi->op[0]), sr = cl_unit(&c, &mi->op[1]);
                if (d != sr && nact < c.nu) {
                    cp[d] = sr;
                    act[nact++] = d;
                }
            } else if (pl && mi->guard < 0 && mi->nop >= 1 && mi->op[0].def) {
                /* (repeatable, unless it reads what it writes) */
                int ok = 1, d = cl_unit(&c, &mi->op[0]);
                for (k = 1; k < mi->nop; k++)
                    if (mi->op[k].def || cl_unit(&c, &mi->op[k]) == d)
                        ok = 0;
                if (ok) {
                    if (nav == navmax) {
                        memmove(av, av + 1, (size_t)(navmax - 1) * sizeof(int));
                        memmove(am, am + 1, (size_t)(navmax - 1) * sizeof *am);
                        nav--;
                    }
                    am[nav] = 0;
                    for (k = 0; k < mi->nop; k++)
                        am[nav] |= 1ul << (cl_unit(&c, &mi->op[k]) & 63);
                    av[nav++] = i;
                }
            }
        }
    }
    /* what nobody reads */
    first = (int *)malloc((size_t)(2 * nb + 2) * sizeof(int));
    last = first + nb + 1;
    lab2blk = (int *)malloc((size_t)(o->nlab + 1) * sizeof(int));
    in = (unsigned *)malloc(((size_t)(2 * nb + 1) * (size_t)w) * sizeof(unsigned));
    out = in + (size_t)nb * w;
    live = out + (size_t)nb * w;
    for (round = 0; round < 8; round++) {
        int removed = 0;
        for (i = 0; i < o->nlab; i++)
            lab2blk[i] = -1;
        for (i = 0; i < ni; i++) {
            if (!i || blk[i] != blk[i - 1])
                first[blk[i]] = i;
            last[blk[i]] = i;
            if (o->i[i].label >= 0 && o->i[i].label < o->nlab)
                lab2blk[o->i[i].label] = blk[i];
        }
        memset(in, 0, (size_t)(2 * nb) * (size_t)w * sizeof(unsigned));
#define CL_STEP(del) \
    for (i = last[b]; i >= first[b]; i--) { \
        struct px_minsn *mi = &o->i[i]; \
        int pl = (del) == 0 ? (plc[i] >= 0 ? plc[i] : (plc[i] = (signed char)plain(mi))) : plain(mi), u0, n, use, def, u; \
        int dead = (del) == 1 && (pl || cl_cmp64(mi)) && mi->nop > 0, any = 0; \
        if ((del) == 2) { \
            /* (a write of one half of a register of two, the other half not read after as it is: the \
               register's value begins here, nothing of the old one is kept. And the other way: where the \
               other half is read after all, a mark made before is taken back - cl_unroll copies the marks \
               with the body, and "a repeat of an earlier instruction of the block" then makes the copy's \
               "MOV Vh, RZ" the "MOV Vh, Vh" that keeps the first copy's half: the low half's write kept \
               its mark, px_ra began V there and gave the upper half's register away between the two \
               (nwc's winding bf16 1x1x1 conv qf4511c96a4266b4a, CUDA error 700 on an address's upper \
               word; ra_lo32 is the same for a write marked 1) */ \
            if (pl && mi->guard < 0) \
                for (k = 0; k < mi->nop; k++) \
                    if ((mi->op[k].def == 1 || mi->op[k].def == 2) && cl_width(o->vkind[mi->op[k].v]) == 2 && mi->op[k].half < 2) { \
                        int r_ = 0, q_, l_; \
                        u = c.ub[mi->op[k].v] + !mi->op[k].half; \
                        l_ = (int)(live[u >> 5] >> (u & 31) & 1); \
                        for (q_ = 0; q_ < mi->nop; q_++) \
                            if (mi->op[q_].v == mi->op[k].v && q_ != k) \
                                r_ = 1; \
                        if (!r_ && !l_) \
                            mi->op[k].def = 2; \
                        else if (l_ && mi->op[k].def == 2 && !strstr(mi->text, "64") && !strstr(mi->text, "WIDE") && \
                                 cl_halfread(o, blk, i, ni, mi->op[k].v, !mi->op[k].half)) { \
                            mi->op[k].def = 1; /* (a write of 32 bits: a wider one has both halves) */ \
                            if (getenv("PX_HALFLOG")) { \
                                char b_[PX_MTEXT + 80]; \
                                px_mprint(o, mi, b_); \
                                fprintf(stderr, "half: %d: the mark is taken back: %s\n", i, b_); \
                            } \
                        } \
                    } \
        } else if (del) { \
            for (k = 0; k < mi->nop && dead; k++) \
                if (mi->op[k].def) { \
                    cl_op(&c, mi, pl, k, &u0, &n, &use, &def); \
                    any = 1; \
                    if (live[u0 >> 5] >> (u0 & 31) & 1) \
                        dead = 0; \
                } \
            if (dead && any) { \
                cl_begin(o, blk, i, ni); \
                gone[i] = 1; \
                mi->text[0] = 0; \
                mi->nop = 0; \
                mi->guard = -1; \
                removed++; \
                continue; \
            } \
        } \
        for (k = 0; k < mi->nop; k++) { \
            cl_op(&c, mi, pl, k, &u0, &n, &use, &def); \
            if (def == 2) \
                for (u = u0; u < u0 + n; u++) \
                    live[u >> 5] &= ~(1u << (u & 31)); \
        } \
        for (k = 0; k < mi->nop; k++) { \
            cl_op(&c, mi, pl, k, &u0, &n, &use, &def); \
            if (use) \
                for (u = u0; u < u0 + n; u++) \
                    live[u >> 5] |= 1u << (u & 31); \
        } \
        if (mi->guard >= 0) { \
            u = c.ub[mi->guard]; \
            live[u >> 5] |= 1u << (u & 31); \
        } \
    }
        /* (plain() of each instruction, kept while the liveness goes round: nothing is changed there - it was a twentieth
           of own SASS's time, every instruction asked again in every round) */
        plc = (signed char *)realloc(plc, (size_t)ni + 1);
        memset(plc, -1, (size_t)ni + 1);
        do {
            ch = 0;
            for (b = nb; b-- > 0;) {
                const struct px_minsn *lm = &o->i[last[b]];
                int uncond = (lm->target >= 0 || !strcmp(lm->text, "EXIT")) && lm->guard < 0 && !lm->fall;
                int t = lm->target >= 0 && lm->target < o->nlab ? lab2blk[lm->target] : -1;
                unsigned *ob = out + (size_t)b * w, *ib = in + (size_t)b * w;
                if (!uncond && b + 1 < nb)
                    for (k = 0; k < w; k++)
                        ob[k] |= in[(size_t)(b + 1) * w + k];
                if (t >= 0)
                    for (k = 0; k < w; k++)
                        ob[k] |= in[(size_t)t * w + k];
                memcpy(live, ob, (size_t)w * sizeof(unsigned));
                CL_STEP(0)
                for (k = 0; k < w; k++)
                    if (live[k] != ib[k]) {
                        ib[k] = live[k];
                        ch = 1;
                    }
            }
        } while (ch);
        for (b = 0; b < nb; b++) {
            memcpy(live, out + (size_t)b * w, (size_t)w * sizeof(unsigned));
            CL_STEP(1)
        }
        if (!removed)
            break;
    }
    /* (with the liveness of the last round: what was removed in it may still count as read, no more) */
    {
        int removed = 0, nfree = 0, nins = 0, nnest = 0, insat[CL_INSMAX], ii;
        struct px_minsn *insm = (struct px_minsn *)malloc(CL_INSMAX * sizeof *insm);
    for (b = 0; b < nb; b++) {
        memcpy(live, out + (size_t)b * w, (size_t)w * sizeof(unsigned));
        CL_STEP(2)
    }
    /* A branch over a few instructions that only compute, load or store: they get its condition as
       their guard and the branch goes, and with it the point where the threads meet again
       (PX_NOIFC: kept). What such an instruction writes and nothing reads after them is a value of
       the guarded stretch alone (4: it begins there). */
    /* (from the last branch back: one inside an arm is taken before the one around it, which can then take the
       arm whole - its label, which no branch names any more, is none. PX_IFCFWD: from the first, as before) */
    for (ii = 0; ii < ni && !getenv("PX_NOIFC"); ii++) {
        struct px_minsn *br = &o->i[i = getenv("PX_IFCFWD") ? ii : ni - 1 - ii];
        int ifclog = getenv("PX_IFCLOG") != 0, noguard0 = getenv("PX_IFCGUARDALL") != 0, armmax = px_isel_safe ? 8 : getenv("PX_IFCARM") ? atoi(getenv("PX_IFCARM")) : 32;
        int ia[2][CL_ARM], na[2], e = -1, join = -1, lt = -1, ok = 1, g = br->guard, arm, x, q;
        int nst = 0, stp[4], std_[4], stneg[4], starm[4];
        int un[2][CL_ARMU], us[2][CL_ARMU], nun[2];
        if (armmax > CL_ARM)
            armmax = CL_ARM;
        na[0] = na[1] = nun[0] = nun[1] = 0;
        if (gone[i] || strcmp(br->text, "BRA") || g < 0 || br->target < 0 || br->target >= o->nlab || br->fall)
            continue;
        for (j = i + 1; j < ni && ok; j++) {
            const struct px_minsn *mi = &o->i[j];
            if (mi->label == br->target) {
                join = j;
                break;
            }
            if (mi->label >= 0 && (refs[mi->label] > 0 || getenv("PX_IFCFWD"))) {
                ok = 0;
                if (ifclog)
                    fprintf(stderr, "ifc: %d: a label in the first arm after %d\n", i, na[0]);
                break;
            }
            if (gone[j] || !mi->text[0])
                continue;
            if (!strcmp(mi->text, "BRA") && mi->guard < 0 && mi->target >= 0 && mi->target < o->nlab && !mi->fall) {
                e = j;
                break;
            }
            if ((!cl_conv(mi, g) && !cl_nestok(mi, g)) || na[0] == armmax) {
                ok = 0;
                if (ifclog)
                    fprintf(stderr, "ifc: %d: first arm, %s: %.30s\n", i, na[0] == armmax ? "too long" : cl_conv(mi, -1) ? "writes the guard" : "not to be guarded", mi->text);
            } else
                ia[0][na[0]++] = j;
        }
        if (!ok || (join < 0 && e < 0))
            continue;
        if (e >= 0) {
            for (j = e + 1; j < ni && (gone[j] || (!o->i[j].text[0] && o->i[j].label < 0)); j++)
                ;
            if (j >= ni || o->i[j].label != br->target || refs[br->target] != 1 || o->i[e].target == br->target) {
                if (ifclog)
                    fprintf(stderr, "ifc: %d: the second arm is elsewhere or reached by others (%d instructions in the first)\n", i, na[0]);
                continue;
            }
            lt = j;
            for (; j < ni && ok; j++) {
                const struct px_minsn *mi = &o->i[j];
                if (j != lt && mi->label == o->i[e].target) {
                    join = j;
                    break;
                }
                if (j != lt && mi->label >= 0 && (refs[mi->label] > 0 || getenv("PX_IFCFWD"))) {
                    ok = 0;
                    if (ifclog)
                        fprintf(stderr, "ifc: %d: a label in the second arm after %d\n", i, na[1]);
                    break;
                }
                if (gone[j] || !mi->text[0])
                    continue;
                if ((!cl_conv(mi, g) && !cl_nestok(mi, g)) || na[1] == armmax) {
                    ok = 0;
                    if (ifclog)
                        fprintf(stderr, "ifc: %d: second arm, %s: %.30s\n", i, na[1] == armmax ? "too long" : cl_conv(mi, -1) ? "writes the guard" : "not to be guarded", mi->text);
                } else
                    ia[1][na[1]++] = j;
            }
            if (!ok || join < 0)
                continue;
        }
        if (na[0] + na[1] == 0)
            continue;
        /* (a MUFU counts for four: ufsm's tanh has 2^x and a reciprocal in a stretch of nine that is
           mostly not run, and with the branch gone "up2 fwd" is 31.8 ms for 27.2. PX_IFCMUFU=n: for n) */
        {
            int mw = getenv("PX_IFCMUFU") ? atoi(getenv("PX_IFCMUFU")) : 4, tooheavy = 0;
            for (arm = 0; arm < 2; arm++) {
                int wsum = na[arm];
                for (x = 0; x < na[arm]; x++)
                    if (!strncmp(o->i[ia[arm][x]].text, "MUFU", 4))
                        wsum += mw - 1;
                if (wsum > armmax)
                    tooheavy = 1;
            }
            if (tooheavy)
                continue;
        }
        /* Instructions under guards of their own (an earlier if-conversion's, "@p LDG; @!p MOV r, 0"): p must be
           written once, unguarded, by a comparison "ISETP.cc.AND p, PT, a, b, PT" earlier in the same arm, and read
           nowhere but in the arm. That comparison then ANDs in the arm's condition, and for the instructions
           under !p a second one, the other way round, does as well: each is under its own guard and the arm's
           at once, and the staging steps of nwc's weight gradient kernel - a bounds check around two loads that
           were each under one already - go without branches, as ptxas has them. (nst: how many such guards) */
        nst = 0;
        for (arm = 0; arm < 2 && ok; arm++)
            for (x = 0; x < na[arm] && ok; x++) {
                const struct px_minsn *mi = &o->i[ia[arm][x]];
                int p = mi->guard, y, z, d = -1, ndf = 0, rd = 1;
                if (p < 0 || p == g)
                    continue;
                for (y = 0; y < nst; y++)
                    if (stp[y] == p)
                        break;
                if (y < nst) {
                    if (mi->gneg)
                        stneg[y] = 1;
                    continue;
                }
                for (y = 0; y < ni && rd; y++) {
                    const struct px_minsn *m2 = &o->i[y];
                    int inarm = 0, isr = m2->guard == p;
                    for (z = 0; z < m2->nop; z++)
                        if (m2->op[z].v == p) {
                            if (m2->op[z].def)
                                ndf++, d = y;
                            else
                                isr = 1;
                        }
                    if (!isr || gone[y])
                        continue;
                    for (z = 0; z < na[arm]; z++)
                        if (ia[arm][z] == y)
                            inarm = 1;
                    if (!inarm)
                        rd = 0;
                }
                if (!rd || ndf != 1 || d < 0 || nst == 4) {
                    ok = 0;
                    break;
                }
                {
                    const struct px_minsn *dm = &o->i[d];
                    size_t tl = strlen(dm->text);
                    for (z = 0; z < x && ia[arm][z] != d; z++)
                        ;
                    if (z == x || dm->guard >= 0 || strncmp(dm->text, "ISETP.", 6) || !strstr(dm->text, ".AND ") || tl < 4 || strcmp(dm->text + tl - 4, ", PT") ||
                        dm->op[0].v != p || dm->op[0].def != 1 || dm->nop >= 9 || tl + 6 >= PX_MTEXT) {
                        ok = 0;
                        break;
                    }
                }
                stp[nst] = p, std_[nst] = d, stneg[nst] = mi->gneg, starm[nst] = arm;
                nst++;
            }
        if (!ok) {
            if (ifclog)
                fprintf(stderr, "ifc: %d: a guard of its own in an arm that cannot take this one too\n", i);
            continue;
        }
        if (nst && nins + 2 * nst > CL_INSMAX)
            continue;
        /* (of each arm: the units it writes before it reads them, 1, and those it reads first, 2) */
        for (arm = 0; arm < 2 && ok; arm++)
            for (x = 0; x < na[arm] && ok; x++) {
                const struct px_minsn *mi = &o->i[ia[arm][x]];
                int pl = plain(mi), pass;
                for (pass = 0; pass < 2; pass++)
                    for (k = 0; k < mi->nop; k++) {
                        int u0, nn, use, def, u, st;
                        cl_op(&c, mi, pl, k, &u0, &nn, &use, &def);
                        if ((pass == 0) != (use != 0))
                            continue;
                        st = use || def != 2 ? 2 : 1;
                        for (u = u0; u < u0 + nn; u++) {
                            for (q = 0; q < nun[arm] && un[arm][q] != u; q++)
                                ;
                            if (q == nun[arm]) {
                                if (q == CL_ARMU) {
                                    ok = 0;
                                    break;
                                }
                                un[arm][q] = u;
                                us[arm][q] = st;
                                nun[arm]++;
                            }
                        }
                    }
            }
        if (!ok)
            continue;
        for (arm = 0; arm < 2; arm++)
            for (x = 0; x < na[arm]; x++) {
                struct px_minsn *mi = &o->i[ia[arm][x]];
                /* (what only computes values of the stretch alone - written whole before anything of the
                   stretch reads them, read by nothing after it nor by the other arm before that writes
                   them - needs no guard: it then waits for no predicate. PX_IFCGUARDALL: guarded too) */
                int free_ = !px_isel_safe && !noguard0 && cl_pure(mi) && mi->nop > 0, ndf = 0, y, nested;
                for (y = 0; y < nst; y++)
                    if (std_[y] == ia[arm][x] || stp[y] == mi->guard)
                        break;
                /* (one of the guards of their own, or what makes one: below. Its whole writes, 4, an earlier
                   if-conversion's - both arms of that one wrote the value - stay whole only where this one's test
                   holds for them too: else what a write before them in the first arm left is lost where their
                   guard is false. The fp8 attention's "@P0 LDS r; @P2 MOV r, 0; @P1 LDS r": the MOV's whole write
                   left r free between the first two, and another value took it) */
                nested = y < nst;
                for (k = 0; k < mi->nop; k++)
                    if (mi->op[k].def && (!nested || mi->op[k].def == 4)) {
                        int v = mi->op[k].v, wd = cl_width(o->vkind[v]), u, y, z, firstv = 1, mine = 1, livej = 0, other = 1, oread = 0, od = mi->op[k].def;
                        ndf++;
                        for (y = 0; y <= x && firstv; y++)
                            for (z = 0; z < o->i[ia[arm][y]].nop; z++)
                                if (o->i[ia[arm][y]].op[z].v == v && (y < x || z < k))
                                    firstv = 0;
                        for (u = c.ub[v]; u < c.ub[v] + wd; u++) {
                            for (q = 0; q < nun[arm] && un[arm][q] != u; q++)
                                ;
                            if (q == nun[arm] || us[arm][q] != 1)
                                mine = 0;
                            for (q = 0; q < nun[!arm] && un[!arm][q] != u; q++)
                                ;
                            if (q == nun[!arm] || us[!arm][q] != 1)
                                other = 0;
                            if (q < nun[!arm] && us[!arm][q] != 1)
                                oread = 1;
                            if (in[(size_t)blk[join] * w + (u >> 5)] >> (u & 31) & 1)
                                livej = 1;
                        }
                        if (nested) {
                            if (!(firstv && mine && (!livej || (arm == 0 && other))))
                                mi->op[k].def = 1;
                            continue;
                        }
                        if (firstv && mine && (!livej || (arm == 0 && other)))
                            mi->op[k].def = 4;
                        if (!(firstv && mine && !livej && !oread && mi->op[k].def == 4 && od == 1) || mi->op[k].half)
                            free_ = 0;
                    }
                if (nested)
                    continue;
                if (free_ && ndf) {
                    for (k = 0; k < mi->nop; k++)
                        if (mi->op[k].def == 4)
                            mi->op[k].def = 1;
                    nfree++;
                    continue;
                }
                mi->guard = g;
                mi->gneg = (unsigned char)(arm == 0 ? !br->gneg : br->gneg);
            }
        for (x = 0; x < nst; x++) {
            struct px_minsn *dm = &o->i[std_[x]];
            int gn = starm[x] == 0 ? !br->gneg : br->gneg, y, pn = -1;
            size_t tl = strlen(dm->text);
            if (stneg[x]) {
                /* (the comparison the other way round, into a predicate of its own, after the first) */
                struct px_minsn *nm = &insm[nins];
                *nm = *dm;
                nm->label = -1;
                cl_isetp_not(nm->text);
                pn = o->nv++;
                o->vkind = (unsigned char *)realloc(o->vkind, (size_t)o->nv + 1);
                o->vkind[pn] = PX_R_PRED;
                c.ub = (int *)realloc(c.ub, ((size_t)o->nv + 1) * sizeof(int));
                c.ub[pn] = c.nu++; /* (a unit of its own: only cl_reorder looks at units after this) */
                nm->op[0].v = pn;
                insat[nins++] = std_[x];
            }
            sprintf(dm->text + tl - 2, "%s\1%c", gn ? "!" : "", '0' + dm->nop);
            dm->op[dm->nop].v = g;
            dm->op[dm->nop].def = 0;
            dm->op[dm->nop].half = 0;
            dm->nop++;
            if (pn >= 0) {
                struct px_minsn *nm = &insm[nins - 1];
                strcpy(nm->text, dm->text);
                cl_isetp_not(nm->text);
                nm->nop = dm->nop;
                nm->op[nm->nop - 1] = dm->op[dm->nop - 1];
            }
            for (y = 0; y < na[starm[x]]; y++) {
                struct px_minsn *mi = &o->i[ia[starm[x]][y]];
                if (mi->guard == stp[x] && mi->gneg && pn >= 0)
                    mi->guard = pn, mi->gneg = 0;
            }
            nnest++;
        }
        refs[br->target]--;
        gone[i] = 1;
        br->text[0] = 0;
        br->nop = 0;
        br->guard = -1;
        br->target = -1;
        if (e >= 0) {
            refs[o->i[e].target]--;
            gone[e] = 1;
            o->i[e].text[0] = 0;
            o->i[e].target = -1;
            o->i[lt].label = -1;
        }
    }
    if (nins) {
        /* (the comparisons the other way round go in after the ones they turn) */
        struct px_minsn *nw = (struct px_minsn *)malloc(((size_t)ni + (size_t)nins + 1) * sizeof *nw);
        int *nb2 = (int *)malloc(((size_t)ni + (size_t)nins + 1) * sizeof(int));
        unsigned char *ng = (unsigned char *)calloc((size_t)ni + (size_t)nins + 1, 1);
        int n2 = 0, y;
        for (i = 0; i < ni; i++) {
            nw[n2] = o->i[i], nb2[n2] = blk[i], ng[n2] = gone[i];
            n2++;
            for (y = 0; y < nins; y++)
                if (insat[y] == i) {
                    nw[n2] = insm[y], nb2[n2] = blk[i], ng[n2] = 0;
                    n2++;
                }
        }
        free(o->i), free(blk), free(gone);
        o->i = nw, blk = nb2, gone = ng;
        o->ni = ni = n2;
    }
    if (getenv("PX_IFCLOG"))
        fprintf(stderr, "ifc: %d guards of their own taken into arms, %d comparisons the other way round\n", nnest, nins);
    free(insm);
    }
#undef CL_STEP
    /* the removed ones go, but for the places of labels; where the first write of a register written by parts
       went, the next write in its block is the first now */
    for (i = 0, j = 0; i < ni; i++) {
        if (gone[i] && o->i[i].label < 0)
            continue;
        if (j != i)
            o->i[j] = o->i[i];
        blk[j] = blk[i];
        j++;
    }
    o->ni = ni = j;
    if (!getenv("PX_NOGVN2"))
        cl_gvn(o); /* (again: the arms if-conversion took in are one block with what was around them now) */
    cl_lvn(o);
    cl_selfold(o);
    cl_minmax(o);
    cl_ldsx4(o);
    cl_lop3(o); /* (after cl_fold: an OR of a shifted value is LEA there, one instruction too) */
    cl_fabs(o);
    cl_rzprop(o);
    cl_widen(o);
    cl_deadlab(o);
    cl_stlfwd(o); /* (again: a call's result that both arms stored is under the two senses of a guard now, and the
                     label where the arms met is gone) */
    cl_dse(o);
    {
        int nv0 = o->nv;
        cl_sinkinv(o);
        cl_iadd3(o);
        cl_lvn(o); /* (again: IADD3 that were two IADD each are the same now) */
        if (o->nv != nv0) {
            c.ub = (int *)realloc(c.ub, (size_t)(o->nv + 1) * sizeof(int));
            c.nu = 0;
            for (i = 0; i < o->nv; i++) {
                c.ub[i] = c.nu;
                c.nu += cl_width(o->vkind[i]);
            }
            c.w = (c.nu + 31) / 32 + 1;
        }
    }
    pre_save(o, &c);
    free(gone);
    free(plc);
    free(refs);
    free(in);
    free(lab2blk);
    free(first);
    free(cp);
    free(blk);
    cleanup_tail(o, &c);
}

/* A register that holds zero, written once by "MOV r, RZ" without a guard, is the zero register where a plain
   instruction (plain()) reads it, the form asked of px_asm first; the MOV goes when nothing reads it any more
   (PX_NORZ; PX_RZLOG). mcc writes "mov.f32 %f, 0f00000000" for the empty half of an fp4 pair, and
   "F2FP.SATFINITE.E2M1.F32.PACK_AB_MERGE_C R, Rz, x, RZ" then waited on that copy, 64 of them in nwc's mxf4
   forward conv, where ptxas names RZ. */
/* A 64-bit value whose lower half is a copy of a 32-bit register made in the same block before it - "MOV V, S;
   SHF.R.S32.HI V.h, RZ, 0x1f, S", PTX's cvt.s64.s32 - has S itself as its lower half: what wrote S writes V's
   lower half, what read S reads it there, and the copy goes (PX_NOWIDEN; PX_WIDENLOG). S is written once, V by
   the copy and once more, by a write of its upper half; nothing reads V before the copy. ptxas makes the pair
   so; nwc's quantising kernels have 50 to 270 such widenings each, and each was a MOV. */
static void cl_widen(struct px_mfunc *o)
{
    int ni = o->ni, nv = o->nv, i, k, n = 0;
    int *ndef, *defat, *firstrd;
    unsigned char *pk, *bad;
    if (getenv("PX_NOWIDEN") || px_isel_safe || ni < 3)
        return;
    ndef = (int *)calloc((size_t)(nv + 1) * 3, sizeof(int));
    defat = ndef + nv + 1, firstrd = defat + nv + 1;
    pk = (unsigned char *)calloc((size_t)(nv + 1) * 2, 1);
    bad = pk + nv + 1;
    for (i = 0; i < nv; i++)
        defat[i] = -1, firstrd[i] = -1;
    for (i = 0; i < o->npack; i++) {
        pk[o->pack[i].g] = 1;
        for (k = 0; k < o->pack[i].n; k++)
            pk[o->pack[i].v[k]] = 1;
    }
    for (i = 0; i < ni; i++) {
        const struct px_minsn *mi = &o->i[i];
        if (mi->guard >= 0 && firstrd[mi->guard] < 0)
            firstrd[mi->guard] = i;
        for (k = 0; k < mi->nop; k++) {
            int v = mi->op[k].v;
            if (mi->op[k].def) {
                ndef[v]++;
                if (defat[v] < 0)
                    defat[v] = i;
                if (mi->guard >= 0 || (mi->op[k].def != 1 && mi->op[k].def != 2 && !(mi->op[k].def == 3 && mi->op[k].half == 1)) || mi->target >= 0)
                    bad[v] = 1;
            }
            if ((!mi->op[k].def || mi->op[k].def == 3) && firstrd[v] < 0)
                firstrd[v] = i;
        }
    }
    for (i = 1; i < ni; i++) {
        struct px_minsn *mi = &o->i[i];
        int V, S, d, j, hi = -1, ok = 1;
        if (mi->nop != 2 || mi->guard >= 0 || strcmp(mi->text, "MOV \1" "0, \1" "1") || (mi->op[0].def != 1 && mi->op[0].def != 2) || mi->op[0].half || mi->op[1].def ||
            mi->op[1].half)
            continue;
        V = mi->op[0].v, S = mi->op[1].v;
        if (o->vkind[V] != PX_R_B64 || o->vkind[S] != PX_R_B32 || V == S || pk[V] || pk[S] || bad[V] || bad[S] || ndef[S] != 1 || ndef[V] != 2 ||
            defat[V] != i || (firstrd[V] >= 0 && firstrd[V] <= i) || (d = defat[S]) < 0 || d >= i)
            continue;
        /* (S written whole by d, which writes nothing else of V; d and the copy in one straight line) */
        for (k = 0; k < o->i[d].nop; k++)
            if (o->i[d].op[k].v == S && (!o->i[d].op[k].def || o->i[d].op[k].half))
                ok = 0;
            else if (o->i[d].op[k].v == V)
                ok = 0;
        for (j = d + 1; j <= i && ok; j++)
            if (o->i[j].label >= 0 || o->i[j - 1].target >= 0 || !strcmp(o->i[j - 1].text, "EXIT"))
                ok = 0;
        /* (the other write of V: its upper half alone, after the copy) */
        for (j = i + 1; j < ni && ok && hi < 0; j++)
            for (k = 0; k < o->i[j].nop; k++)
                if (o->i[j].op[k].v == V && o->i[j].op[k].def) {
                    hi = j;
                    if (o->i[j].op[k].half != 1)
                        ok = 0;
                }
        if (!ok || hi < 0)
            continue;
        for (k = 0; k < o->i[d].nop; k++)
            if (o->i[d].op[k].v == S)
                o->i[d].op[k].v = V, o->i[d].op[k].half = 0;
        for (j = d + 1; j < ni; j++) {
            struct px_minsn *mj = &o->i[j];
            for (k = 0; k < mj->nop; k++)
                if (mj->op[k].v == S && !mj->op[k].def)
                    mj->op[k].v = V, mj->op[k].half = 0;
        }
        mi->text[0] = 0;
        mi->nop = 0;
        ndef[S] = 0;
        n++;
    }
    if (n) {
        for (i = 0, k = 0; i < ni; i++)
            if (o->i[i].text[0] || o->i[i].label >= 0 || o->i[i].target >= 0)
                { if (k != i) o->i[k] = o->i[i]; k++; }
        o->ni = k;
    }
    if (getenv("PX_WIDENLOG"))
        fprintf(stderr, "widen: %d 64-bit values have their 32-bit source as their lower half\n", n);
    free(ndef);
    free(pk);
}

static void cl_rzprop(struct px_mfunc *o)
{
    int ni = o->ni, nv = o->nv, i, k, nrz = 0, ngone = 0;
    int *ndef, *nuse, *fake, *keep = o->phys;
    unsigned char *zero;
    if (getenv("PX_NORZ") || ni < 2)
        return;
    ndef = (int *)calloc((size_t)nv + 1, sizeof(int));
    nuse = (int *)calloc((size_t)nv + 1, sizeof(int));
    fake = (int *)malloc(((size_t)nv + 1) * sizeof(int));
    zero = (unsigned char *)calloc((size_t)nv + 1, 1);
    for (i = 0; i < ni; i++) {
        const struct px_minsn *mi = &o->i[i];
        for (k = 0; k < mi->nop; k++)
            if (mi->op[k].def)
                ndef[mi->op[k].v] += mi->op[k].half || mi->op[k].def != 1 || mi->guard >= 0 ? 2 : 1;
            else
                nuse[mi->op[k].v]++;
        if (mi->guard >= 0)
            nuse[mi->guard]++;
    }
    for (i = 0; i < nv; i++)
        fake[i] = -1;
    for (i = 0; i < ni; i++) {
        const struct px_minsn *mi = &o->i[i];
        if (mi->guard < 0 && mi->nop == 1 && mi->op[0].def == 1 && !mi->op[0].half &&
            (!strcmp(mi->text, "MOV \1" "0, RZ") || !strcmp(mi->text, "MOV \1" "0, 0x0")) &&
            (o->vkind[mi->op[0].v] == PX_R_B32 || o->vkind[mi->op[0].v] == PX_R_F32))
            zero[mi->op[0].v] = 1;
    }
    for (i = 0; i < nv; i++)
        if (ndef[i] != 1)
            zero[i] = 0;
    for (i = 0; i < ni; i++) {
        struct px_minsn *mi = &o->i[i], t;
        int ntok = 0;
        const char *q;
        if (!mi->text[0] || !plain(mi) || !strncmp(mi->text, "MOV ", 4))
            continue;
        for (q = mi->text; *q; q++)
            ntok += *q == 1;
        if (ntok != mi->nop)
            continue; /* (operands the text does not name: a pack's) */
        for (k = 1; k < mi->nop; k++) {
            char line[PX_MTEXT + 80], *w;
            const char *er;
            struct sass_insn si;
            int x, np = 0, nr = 0, ok;
            if (mi->op[k].def || mi->op[k].half || !zero[mi->op[k].v] || k > 9)
                continue;
            /* (the text with "RZ" for operand k, the later operands one down) */
            t = *mi;
            w = t.text;
            for (q = mi->text; *q && (size_t)(w - t.text) < PX_MTEXT - 4; q++) {
                if (q[0] == 1 && q[1] - '0' == k) {
                    memcpy(w, "RZ", 2), w += 2, q++;
                } else if (q[0] == 1 && q[1] - '0' > k) {
                    *w++ = 1, *w++ = (char)(q[1] - 1), q++;
                } else
                    *w++ = *q;
            }
            *w = 0;
            if (*q)
                continue;
            for (x = k; x + 1 < t.nop; x++)
                t.op[x] = t.op[x + 1];
            t.nop--;
            for (x = 0; x < t.nop; x++)
                fake[t.op[x].v] = -1;
            if (t.guard >= 0)
                fake[t.guard] = -1;
            for (x = 0; x < t.nop; x++)
                if (fake[t.op[x].v] < 0)
                    fake[t.op[x].v] = o->vkind[t.op[x].v] == PX_R_PRED ? np++ : 8 + 8 * nr++;
            if (t.guard >= 0 && fake[t.guard] < 0)
                fake[t.guard] = np++;
            ok = np <= 6;
            if (ok) {
                o->phys = fake;
                px_mprint_phys(o, &t, line);
                o->phys = keep;
                ok = px_asm(line, 0, &si, &er) != 0 && si.cls >= 0;
            }
            for (x = 0; x < t.nop; x++)
                fake[t.op[x].v] = -1;
            if (t.guard >= 0)
                fake[t.guard] = -1;
            if (!ok)
                continue;
            nuse[mi->op[k].v]--;
            *mi = t;
            nrz++;
            k--; /* (the operand that is k now) */
        }
    }
    for (i = 0; i < ni; i++) {
        struct px_minsn *mi = &o->i[i];
        if (mi->guard < 0 && mi->nop == 1 && mi->label < 0 && zero[mi->op[0].v] && !nuse[mi->op[0].v] && mi->op[0].def) {
            mi->text[0] = 0;
            mi->nop = 0;
            ngone++;
        }
    }
    if (ngone) {
        for (i = 0, k = 0; i < ni; i++)
            if (o->i[i].text[0] || o->i[i].label >= 0 || o->i[i].target >= 0)
                { if (k != i) o->i[k] = o->i[i]; k++; }
        o->ni = k;
    }
    if (getenv("PX_RZLOG"))
        fprintf(stderr, "rz: %d operands are the zero register, %d copies of zero gone\n", nrz, ngone);
    free(ndef);
    free(nuse);
    free(fake);
    free(zero);
}

/* (PX_PRECHECK: the same function - the instructions as text, their labels, branches and guards, the registers' kinds
   and the packs) */
static int mf_same(const struct px_mfunc *a, const struct px_mfunc *b)
{
    char la[PX_MTEXT + 80], lb[PX_MTEXT + 80];
    int i;
    if (getenv("PX_PRECHECKLOG"))
        fprintf(stderr, "precheck: ni %d %d nv %d %d npack %d %d nlab %d %d frame %ld %ld vkind %d\n", a->ni, b->ni, a->nv, b->nv, a->npack, b->npack,
                a->nlab, b->nlab, a->frame, b->frame, a->nv == b->nv ? memcmp(a->vkind, b->vkind, (size_t)a->nv) : -9);
    if (a->ni != b->ni || a->nv != b->nv || a->npack != b->npack || a->nlab != b->nlab || a->frame != b->frame ||
        a->uses_desc != b->uses_desc || a->nselur != b->nselur || memcmp(a->selur, b->selur, sizeof a->selur) ||
        memcmp(a->vkind, b->vkind, (size_t)a->nv))
        return 0;
    for (i = 0; i < a->npack; i++) {   /* (a pack's v past its n is not set) */
        int k;
        if (a->pack[i].g != b->pack[i].g || a->pack[i].n != b->pack[i].n)
            return 0;
        for (k = 0; k < a->pack[i].n && k < 4; k++)
            if (a->pack[i].v[k] != b->pack[i].v[k])
                return 0;
    }
    for (i = 0; i < a->ni; i++) {
        const struct px_minsn *x = &a->i[i], *y = &b->i[i];
        int k;
        if (x->label != y->label || x->target != y->target || x->fall != y->fall || x->stmt != y->stmt || x->nop != y->nop) {
            if (getenv("PX_PRECHECKLOG"))
                fprintf(stderr, "precheck: %d: label %d %d target %d %d stmt %d %d nop %d %d\n", i, x->label, y->label, x->target, y->target, x->stmt, y->stmt, x->nop, y->nop);
            return 0;
        }
        for (k = 0; k < x->nop; k++)
            if (x->op[k].def != y->op[k].def)
                return 0;
        px_mprint(a, x, la);
        px_mprint(b, y, lb);
        if (strcmp(la, lb)) {
            if (getenv("PX_PRECHECKLOG"))
                fprintf(stderr, "precheck: %d: %s | %s\n", i, la, lb);
            return 0;
        }
    }
    return 1;
}
static struct px_mfunc *px_isel_full(const struct px_module *m, const struct px_func *f, const char **err);

struct px_mfunc *px_isel(const struct px_module *m, const struct px_func *f, const char **err)
{
    px_isel_forget();
    px_isel_lsused = 0;
    {
        struct px_mfunc *o = pre_take(m, f);
        if (o && getenv("PX_PRECHECK")) {
            const int lsu = px_isel_lsused, nc = px_isel_ncoal;
            struct px_mfunc *o2 = px_isel_full(m, f, err);
            if (!o2 || !mf_same(o, o2)) {
                fprintf(stderr, "px: %s: PX_PRECHECK: the selection resumed after cleanup differs from the one made in full\n", f->name);
                abort();
            }
            px_mfree(o2);
            px_isel_lsused = lsu, px_isel_ncoal = nc;
        }
        if (o)
            return o;
    }
    return px_isel_full(m, f, err);
}

static struct px_mfunc *px_isel_full(const struct px_module *m, const struct px_func *f, const char **err)
{
    static char errbuf[400];
    static struct is s;
    int i;
    long tot;
    pre_m = m;
    memset(&s, 0, sizeof s);
    s.selmax = getenv("PX_NOSELUR") ? 0 : 12;
    s.m = m;
    s.f = f;
    s.o = (struct px_mfunc *)calloc(1, sizeof *s.o);
    s.o->f = f;
    s.o->nlab = f->nst;
    s.stack[0] = f;
    for (i = 0; i < f->nreg; i++)
        (void)newv(&s, f->reg[i].kind);
    (void)local_off(&s, "", &tot);
    s.top = tot;
    /* (where shared memory begins, block number << 24, once: PX_NOSHB: at each address) */
    s.shb = -1;
    if (!getenv("PX_NOSHB") && !SASS_SM8X) {
        s.shb = newv(&s, PX_R_B32);
        E(&s, "S2R @0, SR_CgaCtaId", 1, R(s.shb));
        E(&s, "SHF.L.U32 @0, $0, 0x18, RZ", 1, R(s.shb));
    }
    body(&s);
    if (s.shb >= 0 && !s.shused && s.o->ni >= 2) {
        memmove(s.o->i, s.o->i + 2, (size_t)(s.o->ni - 2) * sizeof *s.o->i);
        s.o->ni -= 2;
    }
    s.o->frame = (s.top + 15) / 16 * 16;
    if (s.bad) {
        strcpy(errbuf, s.err);
        *err = errbuf;
        px_mfree(s.o);
        return 0;
    }
    cleanup(s.o);
    return s.o;
}

void px_mfree(struct px_mfunc *o)
{
    if (!o)
        return;
    free(o->i);
    free(o->vkind);
    free(o->phys);
    free(o->pack);
    free(o);
}

/* An instruction's text with register names from reg(v, half) (0: the virtual ones, "V12" / "VP3"). */
int px_mprint(const struct px_mfunc *o, const struct px_minsn *mi, char *b)
{
    int n = 0;
    const char *p;
    if (mi->guard >= 0)
        n += sprintf(b + n, "@%sVP%d ", mi->gneg ? "!" : "", mi->guard);
    for (p = mi->text; *p; p++) {
        if (*p == '\1') {
            const struct px_mop *q = &mi->op[p[1] - '0'];
            p++;
            if (o->vkind[q->v] == PX_R_PRED)
                n += sprintf(b + n, "VP%d", q->v);
            else
                n += sprintf(b + n, "V%d%s", q->v, q->half ? "h" : "");
        } else
            b[n++] = *p;
    }
    if (mi->target >= 0)
        n += sprintf(b + n, " L%d", mi->target);
    b[n] = 0;
    return n;
}

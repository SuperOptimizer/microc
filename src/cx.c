/* Compile-time evaluation of constexpr functions: an interpreter of the IR as the parser made it.

   A function declared constexpr is kept as it was read (cx_register: a copy of its IR before any optimisation). A call
   of it with constant arguments is worked out here (cx_eval) where a constant is required, and wherever else the
   arguments are constants: the result is then a number, or the bytes of a structure, in the program.

   What an evaluation may touch: its arguments, the objects it makes itself (the locals of the functions it runs and
   the copies passed by value), and the unit's constexpr objects and string literals, which it only reads. An address
   is an object and a place in it, so that every access is checked: outside the object, in an object whose function
   has returned, through a null pointer, of bytes never written. Arithmetic is the target's: integers by ir.c's
   fold_int, the one definition the optimiser folds with; float and double by sf.c in IEEE round to nearest whatever
   the function's floating-point mode. Undefined behaviour ends the evaluation with its reason: a signed sum,
   difference, product or negation that does not fit (the parser lists the signed operations of a constexpr body:
   the IR's ADD does not say), a division by zero or of the least integer by -1, a shift by the width or more, a
   conversion of a floating value that the integer type cannot hold, a false [[assume]].

   Limits: cx_max_steps instructions (2^26; -fconstexpr-steps=N), calls 256 deep, 16 MiB of objects alive at a time. */
#include "ir.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

u64 cx_max_steps = (u64)1 << 26;
#define CX_DEPTH 256
#define CX_MEM ((u64)16 << 20)

/* ---- the functions ---- */

typedef struct CxFn {
    Func f;     /* a copy: ins, blk (with preds), xargs, slots, param_ty */
    u32 *preds; /* all predecessor lists */
    u8 *sgn;    /* by instruction: a signed operation of the program's (overflow is undefined) */
    const char *name;
} CxFn;

static CxFn **cx_fns; /* by object symbol */
static u32 cx_nfns;

static void *dupm(const void *p, size_t n)
{
    void *q = xmalloc(n ? n : 1);
    if (n)
        memcpy(q, p, n);
    return q;
}

void cx_register(Func *f, const u32 *sgn, u32 nsgn)
{
    CxFn *c = (CxFn *)xmalloc(sizeof(CxFn));
    u32 b, np = 0, at = 0, k;
    if (f->sym >= cx_nfns) {
        u32 n = cx_nfns ? cx_nfns : 256;
        while (n <= f->sym)
            n *= 2;
        cx_fns = (CxFn **)xrealloc(cx_fns, n * sizeof(CxFn *));
        memset(cx_fns + cx_nfns, 0, (n - cx_nfns) * sizeof(CxFn *));
        cx_nfns = n;
    }
    memset(c, 0, sizeof *c);
    c->f = *f;
    c->f.ins = (Ins *)dupm(f->ins, f->nins * sizeof(Ins));
    c->f.blk = (Block *)dupm(f->blk, f->nblk * sizeof(Block));
    c->f.xargs = (u32 *)dupm(f->xargs, f->nxargs * sizeof(u32));
    c->f.slots = (Slot *)dupm(f->slots, f->nslots * sizeof(Slot));
    c->f.param_ty = (u8 *)dupm(f->param_ty, f->nparams);
    for (b = 1; b < f->nblk; b++)
        np += f->blk[b].npreds;
    c->preds = (u32 *)xmalloc((np + 1) * sizeof(u32));
    for (b = 1; b < f->nblk; b++) {
        if (f->blk[b].npreds)
            memcpy(c->preds + at, f->blk[b].preds, f->blk[b].npreds * sizeof(u32));
        c->f.blk[b].preds = c->preds + at;
        at += f->blk[b].npreds;
    }
    c->sgn = (u8 *)xmalloc(f->nins + 1);
    memset(c->sgn, 0, f->nins + 1);
    for (k = 0; k < nsgn; k++)
        if (sgn[k] < f->nins)
            c->sgn[sgn[k]] = 1;
    c->name = f->name;
    cx_fns[f->sym] = c; /* (a second definition is the parser's error) */
}

int cx_is_fn(u32 sym)
{
    return sym < cx_nfns && cx_fns[sym] != 0;
}

/* ---- objects and addresses ---- */

typedef struct CxObj {
    u8 *p;    /* the bytes */
    u8 *init; /* by byte: written (0: a read-only object of the unit, all of it is) */
    u64 size;
    u32 sym;  /* a read-only object of the unit: 1 + its symbol */
    u8 dead;  /* the function it was a local of has returned */
    u8 top;   /* a variable of the function the call stands in: nothing the evaluation may read or write */
} CxObj;

static CxObj *objs;
static u32 nobjs, capobjs;
static u64 mem_live;

/* An address: bit 63, the object's number in bits 36 to 62, and the place in it, plus PBIAS, below: sums and
   differences of addresses and integers are the machine's, and a place before or after the object is still a place of
   that object (and an error when it is read or written). 0 is the null pointer; anything else without bit 63 is a
   number, not an address. */
#define PTAG ((u64)1 << 63)
#define PBIAS ((u64)1 << 35)
#define POFF(p) ((i64)((p) & (((u64)1 << 36) - 1)) - (i64)PBIAS)
#define POBJ(p) ((u32)(((p) >> 36) & 0x7ffffff))
#define PMAKE(o, off) (PTAG | ((u64)(o) << 36) | (u64)((i64)PBIAS + (i64)(off)))

/* ---- an evaluation ---- */

typedef struct Frame {
    CxFn *fn;    /* 0: the caller of the evaluation, whose values are worked out when asked for */
    Func *f;
    u64 *val;    /* by instruction */
    u32 *slot;   /* by stack slot: 1 + its object, 0 not made yet */
    u64 *args;
    u32 nargs;
    u32 at;      /* the instruction being run (for the place of an error) */
    struct Frame *up;
} Frame;

static u64 steps;
static u32 depth;
static u32 top_slots; /* the slots the function the call stands in had before the call was read: its variables. Later ones
                         are the temporaries of the call's own arguments (the result of another call, say) */
static char why[320];
static u32 why_loc;
static char chain[512];
static int failed;

/* the unit's read-only objects (parse.c) */
const u8 *cx_object(u32 sym, u64 *size, int *is_cx);
const char *cx_sym_name(u32 sym);

static u64 fail(Frame *fr, const char *fmt, const char *a, long b)
{
    if (!failed) {
        Frame *q;
        size_t n = 0;
        failed = 1;
        sprintf(why, fmt, a, b);
        why_loc = fr && fr->f && fr->at < fr->f->nins ? fr->f->ins[fr->at].loc : 0;
        chain[0] = 0;
        for (q = fr; q; q = q->up) {
            const char *nm = q->fn ? q->fn->name : 0;
            if (nm && n + strlen(nm) + 8 < sizeof chain) {
                sprintf(chain + n, "%s%s", n ? " <- " : "", nm);
                n += strlen(chain + n);
            }
        }
    }
    return 0;
}

static u32 cxo_new(Frame *fr, u64 size)
{
    CxObj *o;
    if (nobjs >= 0x7fffffe)
        return (u32)fail(fr, "too many objects%s (%ld)", "", (long)nobjs);
    if (mem_live + size > CX_MEM)
        return (u32)fail(fr, "more than 16 MiB of objects%s (%ld more bytes asked)", "", (long)size);
    if (nobjs == capobjs) {
        capobjs = capobjs ? capobjs * 2 : 64;
        objs = (CxObj *)xrealloc(objs, capobjs * sizeof(CxObj));
    }
    o = &objs[nobjs];
    memset(o, 0, sizeof *o);
    o->p = (u8 *)xmalloc((size_t)size + 1);
    o->init = (u8 *)xmalloc((size_t)size + 1);
    memset(o->p, 0, (size_t)size + 1);
    memset(o->init, 0, (size_t)size + 1);
    o->size = size;
    mem_live += size;
    return ++nobjs; /* 1 + index */
}

static void obj_end(u32 o)
{
    CxObj *x = &objs[o - 1];
    if (x->sym || x->dead)
        return;
    free(x->p);
    free(x->init);
    x->p = x->init = 0;
    x->dead = 1;
    mem_live -= x->size;
}

/* the object of a read-only object of the unit, made when its address is first taken; 0: not one the evaluation may read */
static u32 obj_of_sym(Frame *fr, u32 sym)
{
    u32 k;
    u64 size = 0;
    int is_cx = 0;
    const u8 *p;
    CxObj *o;
    for (k = 0; k < nobjs; k++)
        if (objs[k].sym == sym + 1)
            return k + 1;
    p = cx_object(sym, &size, &is_cx);
    if (!p)
        return 0;
    if (nobjs >= 0x7fffffe)
        return (u32)fail(fr, "too many objects%s (%ld)", "", (long)nobjs);
    if (nobjs == capobjs) {
        capobjs = capobjs ? capobjs * 2 : 64;
        objs = (CxObj *)xrealloc(objs, capobjs * sizeof(CxObj));
    }
    o = &objs[nobjs];
    memset(o, 0, sizeof *o);
    o->p = (u8 *)p; /* (never written: mem_put refuses) */
    o->size = size;
    o->sym = sym + 1;
    return ++nobjs;
}

/* the n bytes at address a, to read (wr 0) or to write; 0 with the reason said */
static CxObj *mem_at(Frame *fr, u64 a, u64 n, int wr, i64 *off)
{
    CxObj *o;
    u32 id;
    i64 at;
    if (!(a & PTAG)) {
        if (!a)
            fail(fr, "%s through a null pointer", wr ? "a write" : "a read", 0);
        else
            fail(fr, "%s through a number that is no object's address", wr ? "a write" : "a read", 0);
        return 0;
    }
    id = POBJ(a);
    at = POFF(a);
    if (!id || id > nobjs) {
        fail(fr, "%s through an address of no object", wr ? "a write" : "a read", 0);
        return 0;
    }
    o = &objs[id - 1];
    if (o->dead) {
        fail(fr, "%s of an object whose function has returned", wr ? "a write" : "a read", 0);
        return 0;
    }
    if (at < 0 || (u64)at + n > o->size) {
        fail(fr, "%s outside an object (at byte %ld of it)", wr ? "a write" : "a read", (long)at);
        return 0;
    }
    if (wr && o->top) {
        fail(fr, "an argument that changes a variable%s", "", 0);
        return 0;
    }
    if (wr && !fr->fn) {
        /* the arguments' own code writes each temporary once; twice is two ways to one value ("c ? f(1) : f(2)"),
           which this reading of the arguments in one line cannot tell apart */
        u64 k;
        for (k = 0; k < n; k++)
            if (o->init && o->init[at + (i64)k]) {
                fail(fr, "an argument that is not a constant expression%s", "", 0);
                return 0;
            }
    }
    if (wr && o->sym) {
        fail(fr, "a write to the constant object '%s'", cx_sym_name(o->sym - 1), 0);
        return 0;
    }
    *off = at;
    return o;
}

static u64 mem_get(Frame *fr, u64 a, u32 n)
{
    i64 at;
    CxObj *o = mem_at(fr, a, n, 0, &at);
    u64 v = 0;
    u32 k;
    if (!o)
        return 0;
    if (o->top)
        return fail(fr, "an argument that is not a constant expression%s", "", 0);
    for (k = 0; k < n; k++) {
        if (o->init && !o->init[at + k])
            return fail(fr, "a read of an object that has no value yet%s (byte %ld of it)", "", (long)(at + k));
        v |= (u64)o->p[at + k] << (8 * k);
    }
    return v;
}

static void mem_put(Frame *fr, u64 a, u32 n, u64 v)
{
    i64 at;
    CxObj *o = mem_at(fr, a, n, 1, &at);
    u32 k;
    if (!o)
        return;
    for (k = 0; k < n; k++) {
        o->p[at + k] = (u8)(v >> (8 * k));
        o->init[at + k] = 1;
    }
}

static void mem_copy(Frame *fr, u64 d, u64 s, u64 n)
{
    i64 da, sa;
    CxObj *od, *os;
    if (!n)
        return;
    os = mem_at(fr, s, n, 0, &sa);
    if (!os)
        return;
    if (os->top) {
        fail(fr, "an argument that is not a constant expression%s", "", 0);
        return;
    }
    od = mem_at(fr, d, n, 1, &da);
    if (!od)
        return;
    memmove(od->p + da, os->p + sa, (size_t)n);
    if (os->init)
        memmove(od->init + da, os->init + sa, (size_t)n); /* (bytes without a value stay so: a structure's padding) */
    else
        memset(od->init + da, 1, (size_t)n);
}

static void mem_set(Frame *fr, u64 d, int c, u64 n)
{
    i64 da;
    CxObj *od;
    if (!n)
        return;
    od = mem_at(fr, d, n, 1, &da);
    if (!od)
        return;
    memset(od->p + da, c, (size_t)n);
    memset(od->init + da, 1, (size_t)n);
}

static u64 sx32(u64 v) { return (u64)(i64)(i32)(u32)v; }

static u64 run(CxFn *c, u64 *args, u32 nargs, Frame *up);
static u64 value(Frame *fr, u32 v);

/* the high 64 bits of a product */
static u64 mulh(u64 a, u64 b, int sgn)
{
    u64 a0 = a & 0xffffffffUL, a1 = a >> 32, b0 = b & 0xffffffffUL, b1 = b >> 32;
    u64 p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    u64 mid = (p00 >> 32) + (p01 & 0xffffffffUL) + (p10 & 0xffffffffUL);
    u64 hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
    if (sgn) {
        if ((i64)a < 0)
            hi -= b;
        if ((i64)b < 0)
            hi -= a;
    }
    return hi;
}

/* does the signed operation of the program's fit its type? */
static int sfits(int op, int w64, u64 x, u64 y, u64 r)
{
    i64 sx = (i64)x, sy = (i64)y, sr = (i64)r;
    if (!w64) {
        i64 w = op == OP_ADD ? sx + sy : op == OP_SUB ? sx - sy : op == OP_MUL ? sx * sy : op == OP_NEG ? -sx : sr;
        return w == (i64)(i32)w; /* (the operands are ints, kept sign-extended: the sum in 64 bits is exact) */
    }
    switch (op) {
    case OP_ADD: return !((sx >= 0) == (sy >= 0) && (sr >= 0) != (sx >= 0));
    case OP_SUB: return !((sx >= 0) != (sy >= 0) && (sr >= 0) != (sx >= 0));
    case OP_NEG: return x != (u64)1 << 63;
    case OP_MUL: {
        u64 hi = mulh(x, y, 1);
        return hi == (sr < 0 ? ~(u64)0 : 0);
    }
    }
    return 1;
}

static const char *const opname[] = {"+", "-", "*"};

/* the value of instruction v, run now */
static u64 step(Frame *fr, u32 v)
{
    Func *f = fr->f;
    Ins *i = &f->ins[v];
    int w64 = i->ty == IT_I64, dbl;
    u64 x, y, r = 0;
    u32 k;
    if (failed)
        return 0;
    fr->at = v;
    switch (i->op) {
    case OP_NOP:
        return 0;
    case OP_CONST:
        return (u64)i->a | ((u64)i->b << 32);
    case OP_FCONST:
        return i->ty == IT_F32 ? (u64)i->a : (u64)i->a | ((u64)i->b << 32);
    case OP_ADDR: {
        u32 o = obj_of_sym(fr, i->a);
        if (failed)
            return 0;
        if (!o)
            return ((u64)1 << 62) | ((u64)i->a << 20) | (u64)(i->b & 0xfffff); /* a function, or an object that is not to be read: a number that says which (see OP_CALL, OP_LOAD) */
        return PMAKE(o, (i64)(i32)i->b);
    }
    case OP_SLOT:
        if (i->a >= f->nslots)
            return fail(fr, "a local that is not there%s", "", 0);
        if (!fr->slot[i->a]) {
            fr->slot[i->a] = cxo_new(fr, f->slots[i->a].size);
            if (failed)
                return 0;
            objs[fr->slot[i->a] - 1].top = !fr->fn && i->a < top_slots;
        }
        return PMAKE(fr->slot[i->a], (i64)(i32)i->b);
    case OP_PARAM:
        if (i->a >= fr->nargs)
            return fail(fr, "a parameter without an argument%s (parameter %ld)", "", (long)i->a);
        return fr->args[i->a];
    case OP_COPY: case OP_PIN:
        return value(fr, i->a);
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_AND: case OP_OR: case OP_XOR:
        x = value(fr, i->a);
        y = value(fr, i->b);
        if (!ir_fold_int(i->op, w64, x, y, &r))
            return fail(fr, "an operation that cannot be worked out%s", "", 0);
        if (fr->fn && fr->fn->sgn[v] && i->op <= OP_MUL && i->op >= OP_ADD && !sfits(i->op, w64, x, y, r))
            return fail(fr, "signed overflow in '%s'", opname[i->op - OP_ADD], 0);
        return w64 ? r : sx32(r);
    case OP_SDIV: case OP_UDIV: case OP_SREM: case OP_UREM:
        x = value(fr, i->a);
        y = value(fr, i->b);
        if (!(w64 ? y : (u64)(u32)y))
            return fail(fr, "a division by zero%s", "", 0);
        if ((i->op == OP_SDIV || i->op == OP_SREM) && (i64)y == -1 && (w64 ? x == (u64)1 << 63 : (i64)x == -(i64)0x80000000L))
            return fail(fr, "signed overflow in a division%s (the least integer by -1)", "", 0);
        if (!ir_fold_int(i->op, w64, x, y, &r))
            return fail(fr, "an operation that cannot be worked out%s", "", 0);
        return w64 ? r : sx32(r);
    case OP_SHL: case OP_SHR: case OP_SAR:
        x = value(fr, i->a);
        y = value(fr, i->b);
        if (y >= (u64)(w64 ? 64 : 32))
            return fail(fr, "a shift by %s%ld bits or by a negative count", "", (long)(i64)y);
        ir_fold_int(i->op, w64, x, y, &r);
        return w64 ? r : sx32(r);
    case OP_NEG:
        x = value(fr, i->a);
        if (fr->fn && fr->fn->sgn[v] && !sfits(OP_NEG, w64, x, 0, 0 - x))
            return fail(fr, "signed overflow in '%s'", "-", 0);
        return w64 ? 0 - x : sx32(0 - x);
    case OP_NOT:
        x = value(fr, i->a);
        return w64 ? ~x : sx32(~x);
    case OP_EQ: case OP_NE: case OP_SLT: case OP_SLE: case OP_SGT: case OP_SGE:
    case OP_ULT: case OP_ULE: case OP_UGT: case OP_UGE:
        x = value(fr, i->a);
        y = value(fr, i->b);
        ir_fold_int(i->op, f->ins[i->a].ty == IT_I64 || f->ins[i->b].ty == IT_I64, x, y, &r);
        return r;
    case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV:
        dbl = i->ty == IT_F64;
        if (i->ty != IT_F32 && i->ty != IT_F64)
            break;
        x = value(fr, i->a);
        y = value(fr, i->b);
        return i->op == OP_FADD ? sf_add(x, y, dbl) : i->op == OP_FSUB ? sf_sub(x, y, dbl) : i->op == OP_FMUL ? sf_mul(x, y, dbl) : sf_div(x, y, dbl);
    case OP_FNEG:
        if (i->ty != IT_F32 && i->ty != IT_F64)
            break;
        return sf_neg(value(fr, i->a), i->ty == IT_F64);
    case OP_FEQ: case OP_FNE: case OP_FLT: case OP_FLE: case OP_FGT: case OP_FGE: {
        int c;
        if (f->ins[i->a].ty != IT_F32 && f->ins[i->a].ty != IT_F64)
            break;
        c = sf_cmp(value(fr, i->a), value(fr, i->b), f->ins[i->a].ty == IT_F64);
        switch (i->op) {
        case OP_FEQ: return c == 0;
        case OP_FNE: return c != 0;
        case OP_FLT: return c == -1;
        case OP_FLE: return c == -1 || c == 0;
        case OP_FGT: return c == 1;
        default: return c == 1 || c == 0;
        }
    }
    case OP_SEXT8: return w64 ? (u64)(i64)(signed char)(u8)value(fr, i->a) : sx32((u64)(i64)(signed char)(u8)value(fr, i->a));
    case OP_SEXT16: return (u64)(i64)(short)(unsigned short)value(fr, i->a);
    case OP_ZEXT8: return value(fr, i->a) & 0xff;
    case OP_ZEXT16: return value(fr, i->a) & 0xffff;
    case OP_SEXT32: return sx32(value(fr, i->a));
    case OP_ZEXT32: return (u64)(u32)value(fr, i->a);
    case OP_TRUNC: return sx32(value(fr, i->a));
    case OP_SITOF: case OP_UITOF:
        if (i->ty != IT_F32 && i->ty != IT_F64)
            break;
        x = value(fr, i->a);
        if (i->op == OP_SITOF)
            return sf_from_i64((i64)x, i->ty == IT_F64);
        return sf_from_u64(f->ins[i->a].ty == IT_I64 ? x : (u64)(u32)x, 0, i->ty == IT_F64);
    case OP_FTOSI: case OP_FTOUI: {
        u64 mag = 0;
        int neg;
        dbl = f->ins[i->a].ty == IT_F64;
        if (f->ins[i->a].ty != IT_F32 && f->ins[i->a].ty != IT_F64)
            break;
        x = value(fr, i->a);
        neg = sf_sign(x, dbl);
        if (!sf_trunc_u64(x, dbl, &mag))
            return fail(fr, "a conversion of a floating value that the integer type cannot hold%s", "", 0);
        if (i->op == OP_FTOUI) {
            if ((neg && mag) || (!w64 && mag > 0xffffffffUL))
                return fail(fr, "a conversion of a floating value that the integer type cannot hold%s", "", 0);
            return w64 ? mag : sx32(mag);
        }
        if (mag > (w64 ? (u64)1 << 63 : (u64)1 << 31) || (!neg && mag == (w64 ? (u64)1 << 63 : (u64)1 << 31)))
            return fail(fr, "a conversion of a floating value that the integer type cannot hold%s", "", 0);
        return neg ? 0 - mag : mag;
    }
    case OP_FEXT: return sf_widen(value(fr, i->a));
    case OP_FTRUNC: return sf_narrow(value(fr, i->a));
    case OP_UMULH: return mulh(value(fr, i->a), value(fr, i->b), 0);
    case OP_SMULH: return mulh(value(fr, i->a), value(fr, i->b), 1);
    case OP_ISCONST: return 0;
    case OP_CLZ: case OP_CTZ: case OP_POPCNT: {
        u32 w = w64 ? 64 : 32, n = 0;
        x = value(fr, i->a);
        if (!w64)
            x = (u64)(u32)x;
        if (i->op == OP_POPCNT) {
            for (k = 0; k < w; k++)
                n += (u32)((x >> k) & 1);
            return n;
        }
        if (!x)
            return fail(fr, "the count of leading or trailing zeros of 0%s", "", 0);
        if (i->op == OP_CTZ)
            while (!((x >> n) & 1))
                n++;
        else
            while (!((x >> (w - 1 - n)) & 1))
                n++;
        return n;
    }
    case OP_BSWAP: {
        u32 w = w64 ? 8 : 4;
        x = value(fr, i->a);
        for (k = 0; k < w; k++)
            r |= ((x >> (8 * k)) & 0xff) << (8 * (w - 1 - k));
        return w64 ? r : sx32(r);
    }
    case OP_BITCAST:
        x = value(fr, i->a);
        return i->ty == IT_I32 ? sx32(x) : i->ty == IT_F32 ? (u64)(u32)x : x;
    case OP_SELECT:
        return value(fr, i->a) ? value(fr, i->b) : value(fr, i->c);
    case OP_ASSUME:
        if (!value(fr, i->a))
            return fail(fr, "a false assumption%s (or a place said not to be reached)", "", 0);
        return 0;
    case OP_LOAD: {
        u32 n = M_SIZE(i->mem);
        x = value(fr, i->a);
        if (failed)
            return 0;
        if (i->mem > M_F64)
            break;
        if (!(x & PTAG) && (x >> 62) == 1)
            return fail(fr, "a read of '%s', which is no constexpr object", cx_sym_name((u32)((x >> 20) & 0xffffffffUL)), 0);
        r = mem_get(fr, x, n);
        switch (i->mem) {
        case M_8S: r = (u64)(i64)(signed char)(u8)r; break;
        case M_16S: r = (u64)(i64)(short)(unsigned short)r; break;
        case M_32: r = i->ty == IT_I64 ? (u64)(u32)r : sx32(r); break;
        }
        if (i->ty == IT_I32)
            r = sx32(r);
        return r;
    }
    case OP_STORE:
        x = value(fr, i->a);
        y = value(fr, i->b);
        if (failed)
            return 0;
        if (i->mem > M_F64)
            break;
        if (!(x & PTAG) && (x >> 62) == 1)
            return fail(fr, "a write to '%s', which is no object of the evaluation", cx_sym_name((u32)((x >> 20) & 0xffffffffUL)), 0);
        mem_put(fr, x, M_SIZE(i->mem), y);
        return 0;
    case OP_MEMCPY:
        x = value(fr, i->a);
        y = value(fr, i->b);
        if (!failed)
            mem_copy(fr, x, y, i->c);
        return 0;
    case OP_MEMZERO:
        x = value(fr, i->a);
        if (!failed)
            mem_set(fr, x, 0, i->c);
        return 0;
    case OP_BYVAL: {
        /* the bytes there, as an argument: a copy that is the called function's */
        u32 o;
        x = value(fr, i->a);
        o = failed ? 0 : cxo_new(fr, i->b);
        if (failed)
            return 0;
        mem_copy(fr, PMAKE(o, 0), x, i->b);
        return PMAKE(o, 0);
    }
    case OP_CALL: {
        u64 av[64], cal;
        u32 n = i->b, sym;
        const char *nm;
        if (i->flags & (IF_ALLOCA | IF_ATOMIC))
            return fail(fr, "%s", i->flags & IF_ALLOCA ? "an array of a length that is not constant" : "an atomic operation", 0);
        cal = value(fr, i->c);
        if (failed)
            return 0;
        if ((cal & PTAG) || (cal >> 62) != 1 || (cal & 0xfffff))
            return fail(fr, "a call through a pointer%s", "", 0);
        sym = (u32)((cal >> 20) & 0xffffffffUL);
        nm = cx_sym_name(sym);
        if (n > 64)
            return fail(fr, "a call with more than 64 arguments%s", "", 0);
        for (k = 0; k < n; k++)
            av[k] = value(fr, f->xargs[i->a + k]);
        if (failed)
            return 0;
        if (cx_is_fn(sym)) {
            r = run(cx_fns[sym], av, n, fr);
            fr->at = v;
            for (k = 0; k < n; k++) /* (the copies passed by value were the called function's) */
                if (f->ins[f->xargs[i->a + k]].op == OP_BYVAL && (av[k] & PTAG) && POBJ(av[k]) && POBJ(av[k]) <= nobjs)
                    obj_end(POBJ(av[k]));
            return i->ty == IT_I32 ? sx32(r) : r;
        }
        if (nm && n == 3 && (strcmp(nm, "memcpy") == 0 || strcmp(nm, "memmove") == 0 || strcmp(nm, "_memcpy") == 0 || strcmp(nm, "_memmove") == 0)) {
            mem_copy(fr, av[0], av[1], av[2]);
            return av[0];
        }
        if (nm && n == 3 && (strcmp(nm, "memset") == 0 || strcmp(nm, "_memset") == 0)) {
            mem_set(fr, av[0], (int)(av[1] & 0xff), av[2]);
            return av[0];
        }
        return fail(fr, "a call of '%s', which is not a constexpr function", nm ? nm : "?", 0);
    }
    }
    return fail(fr, "something a constant expression cannot have%s (IR operation %ld)", "", (long)i->op);
}

/* the value of v where it is used: what its instruction left, or (a constant, an address; anything in the caller of
   the evaluation) worked out now */
static u64 value(Frame *fr, u32 v)
{
    Ins *i = &fr->f->ins[v];
    if (!fr->fn || !i->blk || i->op == OP_CONST || i->op == OP_FCONST || i->op == OP_ADDR || i->op == OP_SLOT) {
        if (!fr->fn && (i->op == OP_STORE || i->op == OP_PHI || i->op == OP_PARAM || i->op == OP_MEMCPY || i->op == OP_MEMZERO ||
                        (i->op == OP_CALL && ((i->flags & IF_SRET) || i->ty == IT_VOID))))
            return fail(fr, "an argument that is not a constant expression%s", "", 0);
        if (!fr->fn && ++steps > cx_max_steps)
            return fail(fr, "more than %s%ld steps (-fconstexpr-steps=N for more)", "", (long)cx_max_steps);
        return step(fr, v);
    }
    return fr->val[v];
}

static u64 run(CxFn *c, u64 *args, u32 nargs, Frame *up)
{
    Frame fr;
    Func *f = &c->f;
    u32 b = 1, from = 0, v, k;
    u64 ret = 0;
    memset(&fr, 0, sizeof fr);
    fr.fn = c;
    fr.f = f;
    fr.up = up;
    if (++depth > CX_DEPTH) {
        depth--;
        return fail(up, "calls more than %s%ld deep", "", (long)CX_DEPTH);
    }
    /* the arguments by parameter number: a block passed in memory (x86-64, OP_BYVAL) is one argument, and its
       parameter is the block's address, with a number for each further doubleword of the block (parse.c, x64_param) */
    fr.args = (u64 *)xmalloc((f->nparams + 1) * sizeof(u64));
    fr.nargs = 0;
    for (k = 0; k < nargs && fr.nargs < f->nparams; k++) {
        fr.args[fr.nargs++] = args[k];
        while (fr.nargs < f->nparams && f->param_ty[fr.nargs] == 0x40)
            fr.args[fr.nargs++] = 0;
    }
    fr.val = (u64 *)xmalloc((f->nins + 1) * sizeof(u64));
    fr.slot = (u32 *)xmalloc((f->nslots + 1) * sizeof(u32));
    memset(fr.slot, 0, (f->nslots + 1) * sizeof(u32));
    while (!failed) {
        Block *bb = &f->blk[b];
        /* the phis, all from the values of the way in */
        if (bb->phis) {
            u32 pi = 0, n = 0;
            u64 tmp[64], *t = tmp;
            for (pi = 0; pi < bb->npreds; pi++)
                if (bb->preds[pi] == from)
                    break;
            for (v = bb->phis; v; v = f->ins[v].next)
                n++;
            if (n > 64)
                t = (u64 *)xmalloc(n * sizeof(u64));
            if (pi == bb->npreds) {
                fail(&fr, "a jump the evaluation cannot follow%s", "", 0);
            } else {
                for (v = bb->phis, k = 0; v; v = f->ins[v].next, k++)
                    t[k] = pi < f->ins[v].b ? value(&fr, f->xargs[f->ins[v].a + pi]) : 0;
                for (v = bb->phis, k = 0; v; v = f->ins[v].next, k++)
                    fr.val[v] = t[k];
            }
            if (t != tmp)
                free(t);
        }
        for (v = bb->first; v && !failed; v = f->ins[v].next) {
            if (++steps > cx_max_steps) {
                fr.at = v;
                fail(&fr, "more than %s%ld steps (-fconstexpr-steps=N for more)", "", (long)cx_max_steps);
                break;
            }
            fr.val[v] = step(&fr, v);
        }
        if (failed)
            break;
        fr.at = bb->last ? bb->last : fr.at;
        if (bb->term == TERM_RET) {
            ret = bb->arg ? value(&fr, bb->arg) : 0;
            break;
        }
        if (bb->term == TERM_JMP) {
            from = b;
            b = bb->succ[0];
        } else if (bb->term == TERM_BR) {
            u64 cnd = value(&fr, bb->arg);
            from = b;
            b = cnd ? bb->succ[0] : bb->succ[1];
        } else {
            fail(&fr, "the end of a function without a return%s", "", 0);
        }
        if (++steps > cx_max_steps)
            fail(&fr, "more than %s%ld steps (-fconstexpr-steps=N for more)", "", (long)cx_max_steps);
    }
    for (k = 0; k < f->nslots; k++)
        if (fr.slot[k])
            obj_end(fr.slot[k]);
    free(fr.val);
    free(fr.slot);
    free(fr.args);
    depth--;
    return ret;
}

/* The call instruction `call` of caller (not placed: its arguments are worked out here from caller's instructions),
   of a constexpr function. 1: *val is the value (of the call's type; floating values as their bits), and for a
   function that returns a structure the ret_size bytes of it are in a new block *bytes (the caller frees it), bytes
   without a value as 0. 0: not a constant; *reason says why and *loc where (0: nowhere in particular). */
/* The arguments of the call being read are not placed in the function (parse.c: cx_call), so a "c ? x : y" among
   them with c not a constant on sight (a call of a constexpr function) leaves its two arms in blocks nothing jumps
   to. parse.c says here which they are: the instruction count when the choice was made, the condition, the block
   of each arm, the block after, and the block the choice stands in (0: none). cx_eval then runs one arm only. */
typedef struct CxBr { u32 pos, cond, yes, no, end, from; } CxBr;
static CxBr *brs;
static u32 nbrs, capbrs;

void cx_branch(u32 pos, u32 cond, u32 yes, u32 no, u32 end, u32 from)
{
    if (!pos) {
        nbrs = 0;
        return;
    }
    if (nbrs == capbrs) {
        capbrs = capbrs ? capbrs * 2 : 16;
        brs = (CxBr *)xrealloc(brs, capbrs * sizeof(CxBr));
    }
    brs[nbrs].pos = pos;
    brs[nbrs].cond = cond;
    brs[nbrs].yes = yes;
    brs[nbrs].no = no;
    brs[nbrs].end = end;
    brs[nbrs++].from = from;
}

int cx_eval(Func *caller, u32 first, u32 nslots0, u32 call, u64 ret_size, u64 *val, u8 **bytes, const char **reason, u32 *loc)
{
    static char msg[900];
    u8 *live; /* by block: its instructions are run (block 0, where what is not placed says it is: always) */
    u32 bi = 0;
    Frame top;
    Ins *ci = &caller->ins[call];
    u64 av[64], r = 0;
    u32 k, n = ci->b, sym;
    int ok;
    *bytes = 0;
    *reason = "";
    *loc = 0;
    if (ci->op != OP_CALL || caller->ins[ci->c].op != OP_ADDR || caller->ins[ci->c].b || !cx_is_fn(caller->ins[ci->c].a) || n > 64)
        return 0;
    sym = caller->ins[ci->c].a;
    memset(&top, 0, sizeof top);
    top.f = caller;
    top.slot = (u32 *)xmalloc((caller->nslots + 1) * sizeof(u32));
    memset(top.slot, 0, (caller->nslots + 1) * sizeof(u32));
    steps = 0;
    depth = 0;
    failed = 0;
    nobjs = 0;
    mem_live = 0;
    top_slots = nslots0;
    /* what the arguments do before they are values, in the order it was written: the results of calls that come
       back in memory, and the copies of those */
    live = (u8 *)xmalloc(caller->nblk + 1);
    memset(live, 0, caller->nblk + 1);
    live[0] = 1;
    for (k = first; k < call && !failed; k++) {
        Ins *x = &caller->ins[k];
        for (; bi < nbrs && brs[bi].pos <= k && !failed; bi++) {
            /* a choice made before this instruction: its condition is known now (all before it has been done) */
            CxBr *b = &brs[bi];
            if (b->from < caller->nblk && live[b->from] && b->yes < caller->nblk && b->no < caller->nblk && b->end < caller->nblk) {
                u64 c = value(&top, b->cond);
                live[c ? b->yes : b->no] = 1;
                live[b->end] = 1;
            }
        }
        if (x->blk >= caller->nblk || !live[x->blk])
            continue;
        if (x->op == OP_STORE || x->op == OP_MEMCPY || x->op == OP_MEMZERO || (x->op == OP_CALL && ((x->flags & IF_SRET) || x->ty == IT_VOID)))
            step(&top, k);
    }
    if (!failed && !live[ci->blk < caller->nblk ? ci->blk : 0])
        fail(&top, "an argument that is not a constant expression%s", "", 0);
    free(live);
    for (k = 0; k < n && !failed; k++)
        av[k] = value(&top, caller->xargs[ci->a + k]);
    if (!failed)
        r = run(cx_fns[sym], av, n, &top);
    if (!failed && (ci->flags & IF_SRET) && ret_size) {
        i64 at;
        CxObj *o = mem_at(&top, av[0], ret_size, 0, &at);
        if (o) {
            *bytes = (u8 *)xmalloc((size_t)ret_size);
            for (k = 0; k < ret_size; k++)
                (*bytes)[k] = !o->init || o->init[at + k] ? o->p[at + k] : 0;
        }
    }
    ok = !failed;
    for (k = 0; k < nobjs; k++)
        obj_end(k + 1);
    free(top.slot);
    if (!ok) {
        sprintf(msg, "%.300s%s%.500s", why, chain[0] ? "; in " : "", chain);
        *reason = msg;
        *loc = why_loc;
        return 0;
    }
    *val = ci->ty == IT_I32 ? sx32(r) : r;
    return 1;
}

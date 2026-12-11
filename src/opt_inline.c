/* Inlining of small functions defined earlier in the translation unit.
   Each small function's optimised IR is kept; a call to it is replaced by a
   copy of that IR, spliced into the caller's control-flow graph. */
#include "ir.h"
#include "../sass/remark.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int opt_size;
int opt_level = 3; /* the default and -O2 and -O3 alike; 1: -O1, -Og; 0: -O0 */
int opt_inline_limit = 12; /* instructions, beyond one per parameter */
int opt_inline_host = 20;  /* the same for host code: a helper of two library calls and a little arithmetic goes into its
                              callers, where what it computes is often already there (ufsm's CPU tests: -1.3 % instructions,
                              no larger; 32 and 48 are no better). -finline-limit=N sets both. */
#define MAX_INLINE_BLOCKS 48
/* Device code: a call costs far more than on the host. ptxas keeps every call of a relocatable text (the driver links each kernel),
   passes the parameters through memory, saves the callee's registers around it, and an object whose address is passed (a
   constructor's this, an out parameter) goes to local memory; nvcc (NVVM) inlines nearly every device function. So device functions
   are inlined up to opt_inline_dev instructions and opt_inline_devblk blocks (-finline-dev=N, -finline-devblk=N; MCC_INLINEDEV /
   MCC_INLINEDEVBLK). */
int opt_inline_dev = 300, opt_inline_devblk = 400;
int opt_inline_oncelim = 500; /* a function called from one place only */
#define ONCE_INLINE_INS ((u32)opt_inline_oncelim)
#define MAX_CALLER_INS 60000 /* (device code: a callee of at most 16 instructions beyond its parameters is inlined into a caller of any size) */

typedef struct Body {
    Ins *ins;
    u32 nins;
    Block *blk;
    u32 nblk;
    u32 *preds; /* all predecessor lists, concatenated */
    u32 *xargs;
    u32 nxargs;
    Slot *slots;
    u32 nslots;
    u8 *param_ty;
    u32 nparams;
    u8 ret_ty;
    u8 has_sret;
    u8 variadic;
    u8 avx;
    u8 fp;
    u8 always; /* always_inline */
    u8 hinted; /* declared inline (opt_inline_mode 3): opt_inline_hint instead of opt_inline_limit */
    u8 once;   /* called from one place only (opt_inline_once): up to ONCE_INLINE_INS there */
    u32 copies;
    u32 size; /* instructions */
} Body;

static Body **bodies; /* by object symbol */
static u32 nbodies;

static void body_free(Body *y)
{
    free(y->ins);
    free(y->blk);
    free(y->preds);
    free(y->xargs);
    free(y->slots);
    free(y->param_ty);
    free(y);
}

static void stash_reset(void);

/* -Rperf: why a function of the unit was not kept for inlining (remark_ir.c names it at the calls in loops) */
static char **why_not;
static u32 nwhy_not;

void inline_reset(void)
{
    u32 k;
    for (k = 0; k < nbodies; k++)
        if (bodies[k])
            body_free(bodies[k]);
    free(bodies);
    bodies = 0;
    nbodies = 0;
    for (k = 0; k < nwhy_not; k++)
        free(why_not[k]);
    free(why_not);
    why_not = 0;
    nwhy_not = 0;
    stash_reset();
}

static void *dup(const void *p, size_t n)
{
    void *q = xmalloc(n);
    if (n)
        memcpy(q, p, n);
    return q;
}

int opt_inline_once; /* the function being compiled has a single call site */
int opt_inline_hint = 48; /* the limit for functions declared inline (the C keyword is a request: clang's is ~5x its default) */
int opt_inline_hot = 40; /* limit at call sites a profile shows to be hot */
/* limit at host call sites that pass the address of one of the caller's locals (a decoder's state, a bit reader): inlined,
   the record no longer escapes and can live in registers (opt_split / slot_carve); one such call left (an init outside the
   loop) keeps every field in memory for the whole function. -finline-slotarg=N; 0: off */
int opt_inline_slotarg = 280;
int opt_hot_shift = 10;  /* hot: runs at least 1/2^n as often as the busiest block of the program */
#define LIMIT (opt_size ? 3 : opt_dev_fn ? opt_inline_dev : opt_cuda ? opt_inline_limit : opt_inline_host)

int opt_inline_mode; /* of the function being optimised: 0 inline by size, 1 always, 2 never, 3 by size, declared inline */
int opt_novec;       /* of the function being optimised: no vector code, which only the processor's back end takes */

static Body *body_copy(Func *f)
{
    Body *y = (Body *)xmalloc(sizeof(Body));
    u32 b, npreds = 0, at = 0;
    for (b = 1; b < f->nblk; b++)
        if (f->blk[b].term != TERM_NONE)
            npreds += f->blk[b].npreds;
    y->size = 0;
    y->always = 0;
    y->ins = (Ins *)dup(f->ins, f->nins * sizeof(Ins));
    y->nins = f->nins;
    y->blk = (Block *)dup(f->blk, f->nblk * sizeof(Block));
    y->nblk = f->nblk;
    y->preds = (u32 *)xmalloc((npreds + 1) * sizeof(u32));
    for (b = 1; b < f->nblk; b++) {
        Block *bb = &y->blk[b];
        if (bb->term == TERM_NONE)
            continue;
        if (bb->npreds)
            memcpy(y->preds + at, f->blk[b].preds, bb->npreds * sizeof(u32));
        bb->preds = y->preds + at;
        at += bb->npreds;
    }
    y->xargs = (u32 *)dup(f->xargs, f->nxargs * sizeof(u32));
    y->nxargs = f->nxargs;
    y->slots = (Slot *)dup(f->slots, f->nslots * sizeof(Slot));
    y->nslots = f->nslots;
    y->param_ty = (u8 *)dup(f->param_ty, f->nparams);
    y->nparams = f->nparams;
    y->ret_ty = f->ret_ty;
    y->has_sret = f->has_sret;
    y->variadic = f->variadic;
    y->avx = f->avx;
    y->fp = f->fp;
    y->copies = f->copies;
    return y;
}

int inline_saved(u32 sym)
{
    return sym < nbodies && bodies[sym] != 0;
}

/* Remembers f's body if it is small and simple enough to inline. */

static void not_kept(u32 sym, const char *fmt, u32 a, u32 b)
{
    char t[200];
    if (!perf_remark_all())
        return;
    if (sym >= nwhy_not) {
        u32 n = nwhy_not ? nwhy_not : 256;
        while (n <= sym)
            n *= 2;
        why_not = (char **)xrealloc(why_not, n * sizeof(char *));
        memset(why_not + nwhy_not, 0, (n - nwhy_not) * sizeof(char *));
        nwhy_not = n;
    }
    sprintf(t, fmt, (unsigned long)a, (unsigned long)b);
    free(why_not[sym]);
    why_not[sym] = (char *)xmalloc(strlen(t) + 1);
    strcpy(why_not[sym], t);
}

void inline_note(u32 sym, const char *why)
{
    not_kept(sym, why, 0, 0);
}

const char *inline_why_not(u32 sym)
{
    return sym < nwhy_not ? why_not[sym] : 0;
}

void inline_save(Func *f)
{
    u32 b, v, count = 0, live = 0;
    Body *y;

    if (f->variadic || f->blk[1].npreds || opt_inline_mode == 2) {
        not_kept(f->sym, f->variadic ? "it is variadic" : opt_inline_mode == 2 ? "it is declared noinline" :
                 "its first block is a loop's head", 0, 0);
        return;
    }
    for (b = 1; b < f->nblk; b++) {
        Block *bb = &f->blk[b];
        if (bb->term == TERM_NONE)
            continue;
        live++;
        for (v = bb->phis; v; v = f->ins[v].next)
            count++;
        for (v = bb->first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            count++;
            if (i->op == OP_VASTART) {
                not_kept(f->sym, "it is variadic", 0, 0);
                return;
            }
            if (i->op == OP_CALL && f->ins[i->c].op == OP_ADDR && f->ins[i->c].a == f->sym) {
                not_kept(f->sym, "it calls itself", 0, 0);
                return; /* recursive */
            }
            /* stack taken by alloca or a variable length array is given back when the function returns: in a
               caller's loop it would pile up (llvm 2004-08-12-InlinerAndAllocas.c ran out of stack). A function
               declared always_inline is taken at its word, as by gcc */
            if (i->op == OP_CALL && (i->flags & IF_ALLOCA) && f->ins[i->c].op == OP_CONST && f->ins[i->c].a == 0 &&
                opt_inline_mode != 1) {
                not_kept(f->sym, "it uses alloca or a variable length array", 0, 0);
                return;
            }
            /* setjmp returns a second time, into a frame that must still be this function's: what the caller holds in
               registers was saved by the call of this function, and is as it was then (llvm 2008-07-13-InlineSetjmp.c:
               main's own variable, written through a pointer before the longjmp, read back as before) */
            if (i->op == OP_CALL && !(i->flags & (IF_ASM | IF_ATOMIC | IF_ALLOCA)) && f->ins[i->c].op == OP_ADDR && opt_obj &&
                opt_obj->syms[f->ins[i->c].a].name) {
                const char *cn = intern_str(opt_obj->syms[f->ins[i->c].a].name);
                if (cn[0] == '_')
                    cn++;
                if (cn[0] == '_')
                    cn++;
                if (strcmp(cn, "setjmp") == 0 || strcmp(cn, "sigsetjmp") == 0 || strcmp(cn, "vfork") == 0 ||
                    strcmp(cn, "getcontext") == 0) {
                    not_kept(f->sym, "it calls setjmp, vfork or getcontext", 0, 0);
                    return;
                }
            }
        }
    }
    /* a function the profile saw running is kept up to a larger size, for
       the call sites that matter */
    if (opt_inline_mode != 1) {
        u32 lim = opt_inline_once ? ONCE_INLINE_INS : f->blk[1].freq > 1 && !opt_size ? (u32)opt_inline_hot :
                  opt_inline_mode == 3 && !opt_size ? (u32)opt_inline_hint : (u32)LIMIT;
        if (opt_dev_fn && !opt_size && (u32)opt_inline_dev > lim)
            lim = (u32)opt_inline_dev;
        if (!opt_dev_fn && !opt_size && (u32)opt_inline_slotarg > lim)
            lim = (u32)opt_inline_slotarg; /* (kept for the call sites that pass a local's address) */
        if (count > lim + f->nparams || live > (opt_dev_fn ? (u32)opt_inline_devblk : MAX_INLINE_BLOCKS)) {
            if (count > lim + f->nparams)
                not_kept(f->sym, "it is %lu instructions after optimisation, over the limit of %lu", count, lim + f->nparams);
            else
                not_kept(f->sym, "it has %lu blocks, over the limit of %lu", live,
                         opt_dev_fn ? (u32)opt_inline_devblk : MAX_INLINE_BLOCKS);
            return;
        }
    }
    if (f->sym < nwhy_not && why_not[f->sym]) {
        free(why_not[f->sym]);
        why_not[f->sym] = 0;
    }
    y = body_copy(f);
    y->size = count;
    y->always = opt_inline_mode == 1;
    y->hinted = opt_inline_mode == 3;
    y->once = opt_inline_once && opt_inline_mode != 2;
    if (f->sym >= nbodies) {
        u32 n = nbodies ? nbodies : 256;
        while (n <= f->sym)
            n *= 2;
        bodies = (Body **)xrealloc(bodies, n * sizeof(Body *));
        memset(bodies + nbodies, 0, (n - nbodies) * sizeof(Body *));
        nbodies = n;
    }
    if (bodies[f->sym])
        body_free(bodies[f->sym]);
    bodies[f->sym] = y;
}

/* Makes f the remembered body of sym again (optimised, ready for code generation). */
static void body_load(Func *f, Body *y, u32 sym);

void inline_restore(Func *f, u32 sym)
{
    body_load(f, bodies[sym], sym);
    f->variadic = 0;
}

static void body_load(Func *f, Body *y, u32 sym)
{
    u32 b;
    ir_func_reset(f);
    if (f->capins < y->nins) {
        f->capins = y->nins * 2;
        f->ins = (Ins *)xrealloc(f->ins, f->capins * sizeof(Ins));
    }
    memcpy(f->ins, y->ins, y->nins * sizeof(Ins));
    f->nins = y->nins;
    if (f->capblk < y->nblk) {
        f->capblk = y->nblk * 2;
        f->blk = (Block *)xrealloc(f->blk, f->capblk * sizeof(Block));
    }
    memcpy(f->blk, y->blk, y->nblk * sizeof(Block));
    f->nblk = y->nblk;
    for (b = 1; b < f->nblk; b++) {
        Block *bb = &f->blk[b];
        if (bb->term == TERM_NONE) {
            bb->npreds = bb->cappreds = 0;
            bb->preds = 0;
            continue;
        }
        bb->cappreds = bb->npreds;
        if (bb->npreds) {
            u32 *p = (u32 *)arena_alloc_raw(&f->arena, bb->npreds * sizeof(u32));
            memcpy(p, y->blk[b].preds, bb->npreds * sizeof(u32));
            bb->preds = p;
        }
    }
    if (f->capxargs < y->nxargs) {
        f->capxargs = y->nxargs * 2;
        f->xargs = (u32 *)xrealloc(f->xargs, f->capxargs * sizeof(u32));
    }
    if (y->nxargs)
        memcpy(f->xargs, y->xargs, y->nxargs * sizeof(u32));
    f->nxargs = y->nxargs;
    if (f->capslots < y->nslots) {
        f->capslots = y->nslots * 2;
        f->slots = (Slot *)xrealloc(f->slots, f->capslots * sizeof(Slot));
    }
    if (y->nslots)
        memcpy(f->slots, y->slots, y->nslots * sizeof(Slot));
    f->nslots = y->nslots;
    if (f->capparams < y->nparams) {
        f->capparams = y->nparams * 2;
        f->param_ty = (u8 *)xrealloc(f->param_ty, f->capparams);
    }
    if (y->nparams)
        memcpy(f->param_ty, y->param_ty, y->nparams);
    f->nparams = y->nparams;
    f->ret_ty = y->ret_ty;
    f->has_sret = y->has_sret;
    f->variadic = y->variadic;
    f->avx = y->avx;
    f->fp = y->fp;
    f->copies = y->copies;
    f->sym = sym;
    ir_rehash(f);
}

/* ---- functions compiled on demand ----
   A function can be put aside as parsed. It is optimised when something
   that is compiled refers to it (after the functions it refers to itself,
   so that they can be inlined into it), and code is generated for it only
   if a reference remains. */

typedef struct Stash {
    Body *y;
    const char *name;
    u8 state; /* 0 none, 1 as parsed, 2 being optimised, 3 optimised */
    u8 mode;  /* opt_inline_mode for it */
    u8 novec; /* opt_novec for it */
    u8 dev;   /* device code only: opt_dev_fn for it */
    u8 once;  /* called from one place only, its address taken nowhere (func_once) */
} Stash;

static Stash *stash; /* by object symbol */
static u32 nstash;

void func_stash(Func *f, int mode)
{
    if (f->sym >= nstash) {
        u32 n = nstash ? nstash : 256;
        while (n <= f->sym)
            n *= 2;
        stash = (Stash *)xrealloc(stash, n * sizeof(Stash));
        memset(stash + nstash, 0, (n - nstash) * sizeof(Stash));
        nstash = n;
    }
    if (stash[f->sym].y)
        body_free(stash[f->sym].y);
    stash[f->sym].y = body_copy(f);
    stash[f->sym].name = f->name;
    stash[f->sym].state = 1;
    stash[f->sym].mode = (u8)(mode & 3);
    stash[f->sym].novec = (u8)(mode >> 2 & 1);
    stash[f->sym].dev = (u8)(mode >> 3 & 1);
}

/* The instructions a call of sym brings into its caller if, as far as can be told while the caller is still being
   read, it will be inlined there: an always_inline function put aside as parsed, with what its own calls of such
   functions bring (four deep), or a body already optimised that is within the limit of its kind; 0 if it stays a
   call or is not known. parse.c's unroller measures a loop's body before its calls are inlined: without this, 16
   copies of a body of four calls of always_inline kernels counted as 16 x 4 calls and became 16 x 4 kernels
   (volcomp.h vf_dct16_inv_avx2: 19758 instructions where the loop as written is 1391). */
static u32 grows(u32 sym, int depth)
{
    Body *y;
    u32 n, v;
    if (sym < nbodies && bodies[sym]) {
        y = bodies[sym];
        if (!y->always && y->size > (y->hinted && !opt_size ? (u32)opt_inline_hint : (u32)LIMIT) + y->nparams)
            return 0;
        return y->size;
    }
    if (sym >= nstash || stash[sym].state != 1 || stash[sym].mode != 1 || !stash[sym].y)
        return 0;
    y = stash[sym].y;
    n = y->nins;
    for (v = 1; v < y->nins && depth < 4; v++)
        if (y->ins[v].op == OP_CALL && y->ins[v].c < y->nins) {
            const Ins *c = &y->ins[y->ins[v].c];
            if (c->op == OP_ADDR && c->b == 0 && c->a != sym)
                n += grows(c->a, depth + 1);
        }
    return n;
}

u32 inline_grows(u32 sym)
{
    return grows(sym, 0);
}

int func_stashed(u32 sym)
{
    return sym < nstash ? stash[sym].state : 0;
}

void func_unstash(Func *f, u32 sym)
{
    body_load(f, stash[sym].y, sym);
    f->name = stash[sym].name;
}

void func_realise(Func *f, u32 sym)
{
    Body *y;
    u32 v;
    if (sym >= nstash || stash[sym].state != 1)
        return;
    stash[sym].state = 2;
    y = stash[sym].y;
    for (v = 1; v < y->nins; v++)
        if (y->ins[v].op == OP_ADDR && y->ins[v].a != sym)
            func_realise(f, y->ins[v].a);
    func_unstash(f, sym);
    opt_inline_mode = stash[sym].mode;
    opt_novec = stash[sym].novec;
    opt_inline_once = stash[sym].once;
    {
        int was = opt_dev_fn;
        opt_dev_fn = stash[sym].dev;
        opt_run(f);
        opt_dev_fn = was;
    }
    opt_inline_mode = 0;
    opt_novec = 0;
    opt_inline_once = 0;
    body_free(stash[sym].y);
    stash[sym].y = body_copy(f);
    stash[sym].state = 3;
}

/* The calls to each function put aside (as parsed) and whether its address is used otherwise: esc[sym] |= 1. Code in
   blocks no path reaches (the trial reads of the unroller) does not count. */
/* (bit 2 of esc[sym]: the address is used otherwise than to read or write the object at a fixed place in it: handed
   on, stored, compared, added to. Bit 4 of esc[0]: one of the functions has assembly in it, which may name anything.) */
void func_refs(u32 *calls, u8 *esc, u32 nsym)
{
    u32 s, v, b, k, n, *ops, *stk = 0, cap = 0;
    u8 *seen = 0;
    for (s = 0; s < nstash; s++) {
        Body *yb = stash[s].y;
        u32 ns = 0;
        if (stash[s].state != 1 || !yb)
            continue;
        seen = (u8 *)xrealloc(seen, yb->nblk + 1);
        memset(seen, 0, yb->nblk + 1);
        if (cap < yb->nblk + 1) {
            cap = yb->nblk + 1;
            stk = (u32 *)xrealloc(stk, cap * sizeof(u32));
        }
        if (yb->nblk > 1) {
            stk[ns++] = 1;
            seen[1] = 1;
        }
        while (ns) {
            Block *bb = &yb->blk[stk[--ns]];
            u32 nsucc = bb->term == TERM_BR ? 2 : bb->term == TERM_JMP ? 1 : 0;
            for (k = 0; k < nsucc; k++)
                if (bb->succ[k] && bb->succ[k] < yb->nblk && !seen[bb->succ[k]]) {
                    seen[bb->succ[k]] = 1;
                    stk[ns++] = bb->succ[k];
                }
        }
        for (v = 1; v < yb->nins; v++) {
            Ins *i = &yb->ins[v];
            b = i->blk;
            if (!b || b >= yb->nblk || !seen[b])
                continue;
            if (i->op == OP_CALL && !(i->flags & (IF_ASM | IF_ATOMIC)) && yb->ins[i->c].op == OP_ADDR && yb->ins[i->c].a < nsym) {
                if (yb->ins[i->c].b || yb->ins[i->c].a == s)
                    esc[yb->ins[i->c].a] |= 3; /* (an offset, or a call of itself) */
                calls[yb->ins[i->c].a]++;
            }
            if (i->op == OP_CALL && (i->flags & IF_ASM))
                esc[0] |= 4;
            IR_OPS(yb, i, ops, n);
            for (k = 0; k < n; k++)
                if (ops[k] < yb->nins && yb->ins[ops[k]].op == OP_ADDR && yb->ins[ops[k]].a < nsym)
                    esc[yb->ins[ops[k]].a] |= (u8)((i->op == OP_LOAD || i->op == OP_STORE) && k == 0 && &ops[k] == &i->a ? 1 : 3);
        }
        for (b = 1; b < yb->nblk; b++) {
            Block *bb = &yb->blk[b];
            if (seen[b] && bb->arg && bb->arg < yb->nins && yb->ins[bb->arg].op == OP_ADDR && yb->ins[bb->arg].a < nsym)
                esc[yb->ins[bb->arg].a] |= 3;
            for (v = bb->phis; v && seen[b]; v = yb->ins[v].next) {
                IR_OPS(yb, &yb->ins[v], ops, n);
                for (k = 0; k < n; k++)
                    if (ops[k] < yb->nins && yb->ins[ops[k]].op == OP_ADDR && yb->ins[ops[k]].a < nsym)
                        esc[yb->ins[ops[k]].a] |= 3;
            }
        }
    }
    free(seen);
    free(stk);
}

/* sym is called from one place only: inlined there whatever its size (up to ONCE_INLINE_INS) */
void func_once(u32 sym)
{
    if (sym < nstash && stash[sym].state == 1 && stash[sym].mode != 2)
        stash[sym].once = 1;
}

static Func *f;
static Body *y;
static u32 *vmap, *bmap, *smap;

static u32 map_value(u32 yv)
{
    Ins *i;
    if (vmap[yv])
        return vmap[yv];
    i = &y->ins[yv];
    switch (i->op) {
    case OP_CONST:
        vmap[yv] = ir_const(f, i->ty, (u64)i->a | ((u64)i->b << 32));
        break;
    case OP_FCONST:
        vmap[yv] = ir_fconst_bits(f, i->ty, (u64)i->a | ((u64)i->b << 32));
        break;
    case OP_ADDR:
        vmap[yv] = ir_addr(f, i->a, (i32)i->b);
        break;
    case OP_SLOT:
        if (smap[i->a] == 0xffffffffU)
            smap[i->a] = ir_new_slot(f, y->slots[i->a].size, y->slots[i->a].align);
        vmap[yv] = ir_slot_addr(f, smap[i->a], (i32)i->b);
        break;
    default:
        die("internal: inlining met an unmapped value (op %d, v%u)", i->op, yv);
    }
    return vmap[yv];
}

/* Replaces call v (in block b) by a copy of body y. Returns the block that
   holds the instructions that followed the call. */
static u32 inline_one(u32 b, u32 v)
{
    u32 yb, yv, k, n, cont, nrets = 0, *rets, *retvals, result = 0;
    u32 first_new = f->nins, argbase = f->ins[v].a, after, inst = 0;
    int ty = f->ins[v].ty;

    if (opt_debug && f->ins[v].loc && f->ins[f->ins[v].c].op == OP_ADDR)
        inst = dwarf_inline(f->ins[f->ins[v].c].a, f->ins[v].loc); /* -g: the copy's code is this call's */

    /* (an always_inline function may have any number of returns) */
    rets = (u32 *)xmalloc((2 * y->nblk + 2) * sizeof(u32));
    retvals = rets + y->nblk + 1;
    vmap = (u32 *)xmalloc((y->nins + y->nblk + y->nslots + 1) * sizeof(u32));
    bmap = vmap + y->nins;
    smap = bmap + y->nblk;
    memset(vmap, 0, (y->nins + y->nblk) * sizeof(u32));
    memset(smap, 0xff, (y->nslots + 1) * sizeof(u32));

    for (yb = 1; yb < y->nblk; yb++)
        if (y->blk[yb].term != TERM_NONE) {
            u32 site = f->blk[b].freq, in = y->blk[1].freq, fr = y->blk[yb].freq;
            bmap[yb] = ir_new_block(f);
            /* the copy's share of the callee's counts */
            if (site && in > 1 && fr) {
                u64 c = (u64)(fr - 1) * (site - 1) / (in - 1);
                f->blk[bmap[yb]].freq = site > 1 && fr > 1 && !c ? 2 : c > 0x7fffffff ? 0x80000000 : (u32)c + 1;
            } else {
                f->blk[bmap[yb]].freq = site;
            }
        }
    /* copy instructions; operands still name callee values */
    for (yb = 1; yb < y->nblk; yb++) {
        Block *ybb = &y->blk[yb];
        if (ybb->term == TERM_NONE)
            continue;
        for (yv = ybb->phis; yv; yv = y->ins[yv].next) {
            u32 p = ir_phi(f, bmap[yb], y->ins[yv].ty), at;
            /* ir_phi sized the argument list for a block with no predecessors yet */
            f->ins[p].b = 0;
            for (k = 0; k < y->ins[yv].b; k++)
                ir_phi_add_arg(f, p, y->xargs[y->ins[yv].a + k]);
            at = f->ins[p].a;
            (void)at;
            vmap[yv] = p;
        }
        for (yv = ybb->first; yv; yv = y->ins[yv].next) {
            Ins *yi = &y->ins[yv];
            u32 nv;
            if (yi->op == OP_PARAM) {
                /* (x86-64: a parameter that is a block of memory has place holders after it that the call has
                   no arguments for, and its argument is the block to copy: the copy is made here) */
                u32 pk, ak = 0, av;
                for (pk = 0; pk < yi->a; pk++)
                    ak += !(y->param_ty[pk] & 0x40);
                if (y->param_ty[yi->a] & 0x40) {
                    vmap[yv] = 0;
                    continue;
                }
                av = f->xargs[argbase + ak];
                if (y->param_ty[yi->a] & 0x80) {
                    Ins *bv = &f->ins[av];
                    u32 size = bv->b, al = bv->c > 8 ? bv->c : 8, src = bv->a;
                    u32 sl = ir_slot_addr(f, ir_new_slot(f, size ? size : 1, al), 0), m;
                    m = ir_raw(f, OP_MEMCPY, IT_VOID, sl, src);
                    f->ins[m].c = size;
                    f->ins[m].mem = (u8)(f->ins[av].c > 16 ? 16 : f->ins[av].c ? f->ins[av].c : 1);
                    ir_insert_before(f, v, m);
                    ir_remove(f, av);
                    f->ins[av].op = OP_NOP;
                    av = sl;
                }
                vmap[yv] = av;
                continue;
            }
            if (yi->op == OP_CALL) {
                nv = ir_call(f, yi->ty, yi->c, y->xargs + yi->a, yi->b, y->xargs[yi->a - 1], yi->flags);
                f->ins[nv].mem = yi->mem;
                f->ins[nv].loc = dwarf_inline_loc(inst, yi->loc);
                ir_remove(f, nv); /* ir_call may have placed it in f->cur */
            } else if (yi->op == OP_XI) {
                u32 cur = f->cur;
                f->cur = 0;
                nv = ir_xi(f, yi->ty, yi->c, y->xargs + yi->a, yi->b);
                f->cur = cur;
                f->ins[nv].mem = yi->mem;
                f->ins[nv].flags = yi->flags;
            } else {
                nv = ir_raw(f, yi->op, yi->ty, yi->a, yi->b);
                f->ins[nv].mem = yi->mem;
                f->ins[nv].loc = dwarf_inline_loc(inst, yi->loc);
                f->ins[nv].flags = yi->flags;
                f->ins[nv].c = yi->c;
            }
            ir_append(f, bmap[yb], nv);
            vmap[yv] = nv;
        }
    }
    /* rewrite operands, terminators and edges into caller terms */
    for (yb = 1; yb < y->nblk; yb++) {
        Block *ybb = &y->blk[yb];
        u32 nb = bmap[yb];
        if (ybb->term == TERM_NONE)
            continue;
        for (yv = f->blk[nb].phis; yv; yv = f->ins[yv].next)
            for (k = 0; k < f->ins[yv].b; k++)
                f->xargs[f->ins[yv].a + k] = map_value(f->xargs[f->ins[yv].a + k]);
        for (yv = f->blk[nb].first; yv; yv = f->ins[yv].next) {
            n = ir_opcount(f, yv);
            for (k = 0; k < n; k++) {
                u32 mapped = map_value(*ir_opref(f, yv, k));
                *ir_opref(f, yv, k) = mapped;
            }
        }
        for (k = 0; k < ybb->npreds; k++)
            ir_add_pred(f, nb, bmap[ybb->preds[k]]);
        f->blk[nb].term = ybb->term;
        f->blk[nb].nounroll = ybb->nounroll;
        if (ybb->term == TERM_RET) {
            rets[nrets] = nb;
            retvals[nrets++] = ybb->arg ? map_value(ybb->arg) : 0;
        } else {
            f->blk[nb].arg = ybb->arg ? map_value(ybb->arg) : 0;
            f->blk[nb].succ[0] = bmap[ybb->succ[0]];
            if (ybb->term == TERM_BR)
                f->blk[nb].succ[1] = bmap[ybb->succ[1]];
        }
    }
    (void)first_new;

    /* split the caller's block after the call */
    cont = ir_new_block(f);
    f->blk[cont].freq = f->blk[b].freq;
    after = f->ins[v].next;
    {
        Block *bb = &f->blk[b], *cb = &f->blk[cont];
        u32 w;
        if (after) {
            cb->first = after;
            cb->last = bb->last;
            bb->last = v;
            f->ins[v].next = 0;
            f->ins[after].prev = 0;
            for (w = after; w; w = f->ins[w].next)
                f->ins[w].blk = cont;
        }
        cb->term = bb->term;
        cb->arg = bb->arg;
        cb->succ[0] = bb->succ[0];
        cb->succ[1] = bb->succ[1];
        n = cb->term == TERM_BR ? 2 : cb->term == TERM_JMP ? 1 : 0;
        for (k = 0; k < n; k++) {
            Block *sb = &f->blk[cb->succ[k]];
            u32 j;
            for (j = 0; j < sb->npreds; j++)
                if (sb->preds[j] == b)
                    sb->preds[j] = cont;
        }
        bb->term = TERM_JMP;
        bb->arg = 0;
        bb->succ[0] = bmap[1];
        ir_add_pred(f, bmap[1], b);
    }
    for (k = 0; k < nrets; k++) {
        f->blk[rets[k]].term = TERM_JMP;
        f->blk[rets[k]].arg = 0;
        f->blk[rets[k]].succ[0] = cont;
        ir_add_pred(f, cont, rets[k]);
    }
    if (ty != IT_VOID) {
        if (nrets == 1) {
            result = retvals[0];
        } else if (nrets > 1) {
            result = ir_phi(f, cont, ty);
            for (k = 0; k < nrets; k++)
                f->xargs[f->ins[result].a + k] = retvals[k];
        } else {
            result = ty == IT_F32 || ty == IT_F64 ? ir_fconst(f, ty, 0.0) : ir_const(f, ty, 0);
        }
        ir_replace(f, v, result);
    } else {
        ir_remove(f, v);
        f->ins[v].op = OP_NOP;
    }
    free(rets);
    free(vmap);
    return cont;
}

/* Inlines calls in fn. Returns the number of calls replaced. */
int inline_calls(Func *fn)
{
    u32 b, v, nx, nblk = fn->nblk;
    int done = 0;
    f = fn;
    for (b = 1; b < nblk; b++) {
        u32 cur = b;
        if (f->blk[b].term == TERM_NONE)
            continue;
        for (v = f->blk[cur].first; v; v = nx) {
            Ins *i = &f->ins[v], *c;
            int ok = 1;
            nx = i->next;
            if (i->op != OP_CALL)
                continue;
            c = &f->ins[ir_resolve(f, i->c)];
            if (c->op != OP_ADDR || c->b != 0 || c->a >= nbodies || !bodies[c->a] || c->a == f->sym)
                continue;
            y = bodies[c->a];
            if (((y->fp ^ f->fp) & ~FP_OWN) && !(opt_dev_fn && opt_fastmath && (!(y->fp & FP_OWN) || !(f->fp & ~y->fp & ~FP_OWN)))) {
                not_kept(c->a, "its floating-point mode (fast-math, contraction, rounding) is not the caller's", 0, 0);
                continue;
            } /* a strict function's arithmetic stays strict, a fast one's fast: each keeps its own body.
                             Device code under --cuda-fast-math is fast as a whole: what a kernel calls from a header,
                             host code as well and so with the host's bits, goes into it and takes its rule - but not
                             a function that asked for its mode itself (FP_OWN: a pragma, an attribute): that one
                             keeps its body unless the caller takes no liberty it does not take */
            if (i->ty != y->ret_ty || (f->nins > MAX_CALLER_INS && !y->always && !(opt_dev_fn && y->size <= 16 + y->nparams))) {
                if (i->ty == y->ret_ty)
                    not_kept(c->a, "the caller is already over %lu instructions", MAX_CALLER_INS, 0);
                continue;
            }
            {
                u32 pk, ak = 0;
                for (pk = 0; pk < y->nparams && ok; pk++) {
                    u32 a;
                    if (y->param_ty[pk] & 0x40)
                        continue; /* the rest of a block of memory */
                    if (ak == i->b) {
                        ok = 0;
                        break;
                    }
                    a = ir_resolve(f, f->xargs[i->a + ak]);
                    f->xargs[i->a + ak] = a;
                    if (y->param_ty[pk] & 0x80) {
                        /* a block of memory: in device code, where the copy can become values; and on the x86-64
                           host from -O2 (a row of a constant table handed over by value: the copy is then stores
                           of its numbers, opt.c const_loads, and the fields fold. MCC_NOHBYVAL: device code only) */
                        if ((!opt_dev_fn && (opt_cuda || opt_arch != ARCH_X64 || opt_level < 2 || getenv("MCC_NOHBYVAL"))) ||
                            f->ins[a].op != OP_BYVAL || !f->ins[a].blk)
                            ok = 0;
                    } else if (f->ins[a].ty != y->param_ty[pk] || f->ins[a].op == OP_BYVAL) {
                        ok = 0;
                    }
                    ak++;
                }
                if (ak != i->b)
                    ok = 0;
            }
            if (!ok)
                continue;
            if (!opt_inline_once && !y->always && !y->once) {
                /* what the profile says about this call decides how much may be copied here */
                u32 fr = f->blk[cur].freq;
                u32 lim = fr == 1 ? 3 : fr && fr - 1 >= (prof_max >> opt_hot_shift) && !opt_size ? (u32)opt_inline_hot :
                          y->hinted && !opt_size ? (u32)opt_inline_hint : (u32)LIMIT;
                if (opt_dev_fn && !opt_size && (u32)opt_inline_dev > lim)
                    lim = (u32)opt_inline_dev;
                if (y->size > lim + y->nparams && !opt_dev_fn && !opt_size && fr != 1 && (u32)opt_inline_slotarg > lim) {
                    u32 ak;
                    for (ak = 0; ak < i->b; ak++)
                        if (f->ins[ir_resolve(f, f->xargs[i->a + ak])].op == OP_SLOT) {
                            lim = (u32)opt_inline_slotarg;
                            break;
                        }
                }
                if (y->size > lim + y->nparams) {
                    not_kept(c->a, "it is %lu instructions, over the limit of %lu at this call", y->size, lim + y->nparams);
                    continue;
                }
            }
            cur = inline_one(cur, v);
            nx = f->blk[cur].first;
            done++;
        }
    }
    return done;
}

static void stash_reset(void)
{
    u32 k;
    for (k = 0; k < nstash; k++)
        if (stash[k].y)
            body_free(stash[k].y);
    free(stash);
    stash = 0;
    nstash = 0;
}

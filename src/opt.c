/* The optimisation pipeline: value numbering with folding and memory
   forwarding, and control-flow simplification. Every pass is near linear. */
#include "ir.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* x == k ? c : e (or x != k ? e : c) where e is c when x is k: the value e, 0 if the select v is not one.
   n == 32 ? 0xffffffff : (1 << n) - 1, in 64 bits, is a bit reader's mask. */
static u32 select_same(Func *f, u32 v)
{
    Ins *i = &f->ins[v], *ci = &f->ins[i->a];
    u32 arm, other;
    u64 kk, want, got;
    if ((i->ty != IT_I32 && i->ty != IT_I64) || (ci->op != OP_EQ && ci->op != OP_NE) || !ir_is_const(f, ci->b, &kk) ||
        getenv("MCC_NOSELSAME"))
        return 0;
    arm = ci->op == OP_EQ ? i->b : i->c;
    other = ci->op == OP_EQ ? i->c : i->b;
    if (!ir_is_const(f, arm, &want) || ir_is_const(f, other, &got) ||
        !ir_eval_with(f, other, ir_resolve(f, ci->a), kk, 5, &got))
        return 0;
    return (i->ty == IT_I64 ? got == want : (u32)got == (u32)want) ? other : 0;
}

static Func *f;

/* ---- CFG orderings and dominators ---- */

static u32 *rpo, nrpo;  /* blocks in reverse postorder */
static u32 *rpo_num;    /* block -> index in rpo, or ~0 if unreachable */
static u32 *idom;       /* immediate dominator */
static u32 *dom_pre, *dom_post; /* dominator tree intervals */
static u32 cap_blocks;

static u32 nsuccs(const Block *b)
{
    return b->term == TERM_BR ? 2 : b->term == TERM_JMP ? 1 : 0;
}

static void compute_rpo(void)
{
    u32 *stack, sp = 0, b, k, n = 0;
    if (cap_blocks < (f->nblk + 1) * 2) { /* room for a preheader per loop */
        cap_blocks = (f->nblk + 1) * 3;
        rpo = (u32 *)xrealloc(rpo, cap_blocks * sizeof(u32));
        rpo_num = (u32 *)xrealloc(rpo_num, cap_blocks * sizeof(u32));
        idom = (u32 *)xrealloc(idom, cap_blocks * sizeof(u32));
        dom_pre = (u32 *)xrealloc(dom_pre, cap_blocks * sizeof(u32));
        dom_post = (u32 *)xrealloc(dom_post, cap_blocks * sizeof(u32));
    }
    stack = (u32 *)xmalloc(f->nblk * 2 * sizeof(u32));
    for (b = 0; b < f->nblk; b++)
        rpo_num[b] = 0xffffffffU;
    stack[sp++] = 1;
    stack[sp++] = 0;
    rpo_num[1] = 0;
    while (sp) {
        Block *bb = &f->blk[stack[sp - 2]];
        k = stack[sp - 1];
        if (k < nsuccs(bb)) {
            u32 s = bb->succ[nsuccs(bb) - 1 - k];
            stack[sp - 1] = k + 1;
            if (rpo_num[s] == 0xffffffffU) {
                rpo_num[s] = 0;
                stack[sp++] = s;
                stack[sp++] = 0;
            }
        } else {
            rpo[n++] = stack[sp - 2];
            sp -= 2;
        }
    }
    nrpo = n;
    for (k = 0; k < n / 2; k++) {
        u32 t = rpo[k];
        rpo[k] = rpo[n - 1 - k];
        rpo[n - 1 - k] = t;
    }
    for (k = 0; k < n; k++)
        rpo_num[rpo[k]] = k;
    free(stack);
}

/* Cooper, Harvey, Kennedy: "A simple, fast dominance algorithm". */
static void compute_dom(void)
{
    u32 k, p, *child, *sibling, *stack, sp = 0, clock = 0;
    int changed;
    compute_rpo();
    for (k = 0; k < f->nblk; k++)
        idom[k] = 0;
    idom[1] = 1;
    do {
        changed = 0;
        for (k = 1; k < nrpo; k++) {
            u32 b = rpo[k], best = 0;
            Block *bb = &f->blk[b];
            for (p = 0; p < bb->npreds; p++) {
                u32 q = bb->preds[p];
                if (rpo_num[q] == 0xffffffffU || !idom[q])
                    continue;
                if (!best) {
                    best = q;
                } else {
                    u32 x = q, y = best;
                    while (x != y) {
                        while (rpo_num[x] > rpo_num[y])
                            x = idom[x];
                        while (rpo_num[y] > rpo_num[x])
                            y = idom[y];
                    }
                    best = x;
                }
            }
            if (idom[b] != best) {
                idom[b] = best;
                changed = 1;
            }
        }
    } while (changed);
    /* number the dominator tree so that dominance is an interval test */
    child = (u32 *)xmalloc(f->nblk * 3 * sizeof(u32));
    sibling = child + f->nblk;
    stack = sibling + f->nblk;
    memset(child, 0, f->nblk * 2 * sizeof(u32));
    for (k = nrpo; k-- > 1;) {
        u32 b = rpo[k];
        sibling[b] = child[idom[b]];
        child[idom[b]] = b;
    }
    stack[sp++] = 1;
    dom_pre[1] = clock++;
    while (sp) {
        u32 b = stack[sp - 1], c = child[b];
        if (c) {
            child[b] = sibling[c];
            dom_pre[c] = clock++;
            stack[sp++] = c;
        } else {
            dom_post[b] = clock++;
            sp--;
        }
    }
    free(child);
}

static int dominates(u32 a, u32 b)
{
    return dom_pre[a] <= dom_pre[b] && dom_post[b] <= dom_post[a];
}

/* For the passes of opt_ssa.c: fn's dominator tree, which opt_dominates reads until the blocks change. A block
   that cannot be reached is dominated by every other (it never runs). */
void opt_dom(Func *fn)
{
    f = fn;
    compute_dom();
}

int opt_dominates(u32 a, u32 b)
{
    return rpo_num[b] == 0xffffffffU || (rpo_num[a] != 0xffffffffU && dominates(a, b));
}

/* ---- value numbering, folding, memory forwarding ---- */

static u32 *vn_tab;
static u32 vn_size;

typedef struct MemEntry {
    u32 addr, val;
    u32 join; /* nonzero: the ways into block join left different values here; val is not set (see mem_phi) */
    u8 mem;
    u8 from_store;
    u8 typed; /* a store of another type has been met since that could be at this address but for the rule that
                 objects are accessed through their own type: what is known holds for loads of this type only */
} MemEntry;

#define MEM_CAP 32
static MemEntry mem_tab[MEM_CAP];
static u32 nmem;

static int is_pure(int op)
{
    /* under FENV_ACCESS a floating-point operation reads the rounding mode and writes the exception flags: it is neither
       shared with an equal one across a call that may change the mode, nor moved, nor dropped */
    if (!(f->fp & FP_RN) && ((op >= OP_FADD && op <= OP_FDIV) || (op >= OP_SITOF && op <= OP_FTRUNC)))
        return 0;
    return ((op >= OP_ADD && op <= OP_ASMOUT) || op == OP_VSPLAT) && op != OP_SDIV && op != OP_UDIV && op != OP_SREM &&
           op != OP_UREM;
}

static u32 mem_size(int mem)
{
    return M_SIZE(mem);
}

/* Splits an address into a base value and a constant offset. */
static u32 addr_base(u32 a, i64 *off)
{
    Ins *i = &f->ins[a];
    u64 c;
    *off = 0;
    if (i->op == OP_ADD && i->ty == IT_I64) {
        if (ir_is_const(f, i->b, &c)) {
            *off = (i64)c;
            return i->a;
        }
        if (ir_is_const(f, i->a, &c)) {
            *off = (i64)c;
            return i->b;
        }
    }
    return a;
}

int opt_strict_aliasing = 1;

/* Accesses of different classes are to objects of different types. */
static int mem_class(int mem)
{
    switch (mem) {
    case M_16S: case M_16U: return 1;
    case M_32: return 2;
    case M_64: return 3;
    case M_F32: return 4;
    case M_F64: return 5;
    }
    return 0; /* character access: may touch anything */
}

/* ---- which object an address is in (x86-64 host; MCC_NOALIASROOT: off) ----
   The root of an address is what it was computed from by adding and subtracting: a local (OP_SLOT), a global object
   (OP_ADDR), a pointer parameter (OP_PARAM with PARAM_PTR), or the result of an allocation (OP_CALL with IF_FRESH).
   Anything else (a pointer read from memory, a phi, a call's result) is its own root, of which nothing is known. Two
   addresses with different known roots are in different objects, except that a parameter may point into a global
   object or where another parameter points, unless it is declared restrict. An address of unknown root can be in a
   local, an allocation or what a restrict parameter points to only if that one's address has escaped: was stored,
   passed to a call, merged in a phi or a select, returned, or used in arithmetic other than the above. (ufsm fit_vox2:
   the stores to its local arrays and through its ic / gv parameters no longer make it read f->delta, f->h, f->lx again;
   LLVM's BasicAA reasons the same way from allocas, globals, noalias arguments and captures.) */
static u32 *al_root;    /* by value, for those that were there when alias_prepare ran: its root, 0 = not yet worked out */
static u8 *al_esc;      /* by value: the address this parameter or allocation gives has escaped */
static u8 *al_slot_esc; /* by slot */
static u32 al_n, al_nslots, al_cap, al_slotcap;
static int al_on, al_deep;
static int opt_noaliasroot = -1;

/* Are roots worked out in this compilation? (parse.c marks the pointer parameters and the allocations for it.
   MCC_ALIASROOT: on other machines than x86-64 too, for testing.) */
int opt_alias_roots(void)
{
    if (opt_noaliasroot < 0)
        opt_noaliasroot = getenv("MCC_NOALIASROOT") != 0 || (opt_arch != ARCH_X64 && !getenv("MCC_ALIASROOT"));
    return !opt_noaliasroot;
}

static int root_known(u32 r)
{
    const Ins *i = &f->ins[r];
    switch (i->op) {
    case OP_SLOT: case OP_ADDR:
        return 1;
    case OP_PARAM:
        return (i->flags & PARAM_PTR) != 0;
    case OP_CALL:
        return (i->flags & IF_FRESH) != 0;
    }
    return 0;
}

static u32 root_of(u32 v, int depth)
{
    const Ins *i;
    u32 r, ra, rb;
    int ka, kb;
    if (v < al_n && al_root[v])
        return al_root[v];
    i = &f->ins[v];
    r = v;
    if (depth > 1000) {
        al_deep = 1; /* (a chain this long is not followed: nothing is concluded from roots in this function) */
    } else if (i->op == OP_COPY || i->op == OP_PIN) {
        r = root_of(i->a, depth + 1);
    } else if ((i->op == OP_ADD || i->op == OP_SUB) && i->ty == IT_I64) {
        /* the pointer is the operand whose root is known (the other is an index, or a pointer of which nothing
           is known: then so is the sum) */
        ra = root_of(i->a, depth + 1);
        rb = root_of(i->b, depth + 1);
        ka = root_known(ra);
        kb = root_known(rb);
        if (ka && !kb)
            r = ra;
        else if (kb && !ka && i->op == OP_ADD)
            r = rb;
    }
    if (v < al_n)
        al_root[v] = r;
    return r;
}

static void root_escapes(u32 v)
{
    u32 r = root_of(v, 0);
    const Ins *i = &f->ins[r];
    if (i->op == OP_SLOT) {
        if (i->a < al_nslots)
            al_slot_esc[i->a] = 1;
    } else if (r < al_n) {
        al_esc[r] = 1;
    }
}

/* Before a pass that asks may_alias: the roots, and which of them escape. */
static int opt_nosharedapart = -1;
static int opt_noasmmem = -1;
static int opt_nomemlru = -1;
static int asm_arith(u32 v);

static void alias_prepare(void)
{
    u32 b, v, k, n;
    if (opt_nosharedapart < 0)
        opt_nosharedapart = getenv("MCC_NOSHAREDAPART") != 0;
    if (opt_noasmmem < 0)
        opt_noasmmem = getenv("MCC_NOASMMEM") != 0;
    if (opt_nomemlru < 0)
        opt_nomemlru = getenv("MCC_NOMEMLRU") != 0;
    al_on = 0;
    al_n = 0;
    if (!opt_alias_roots() || (opt_cuda && !opt_dev_fn) || opt_level < 2)
        return;
    if (opt_dev_fn) { /* device code: since SPEC 5.3 (restrict was not looked at there) */
        static int off = -1;
        if (off < 0)
            off = getenv("MCC_NODEVRESTRICT") != 0;
        if (off)
            return;
    }
    if (al_cap < f->nins) {
        al_cap = f->nins * 2;
        al_root = (u32 *)xrealloc(al_root, al_cap * sizeof(u32));
        al_esc = (u8 *)xrealloc(al_esc, al_cap);
    }
    if (al_slotcap < f->nslots + 1) {
        al_slotcap = f->nslots * 2 + 16;
        al_slot_esc = (u8 *)xrealloc(al_slot_esc, al_slotcap);
    }
    memset(al_root, 0, f->nins * sizeof(u32));
    memset(al_esc, 0, f->nins);
    memset(al_slot_esc, 0, f->nslots + 1);
    al_n = f->nins;
    al_nslots = f->nslots;
    al_deep = 0;
    for (b = 1; b < f->nblk; b++) {
        Block *bb = &f->blk[b];
        for (v = bb->phis; v; v = f->ins[v].next)
            for (k = 0; k < f->ins[v].b; k++)
                root_escapes(f->xargs[f->ins[v].a + k]);
        for (v = bb->first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            switch (i->op) {
            case OP_LOAD: case OP_MEMCPY: case OP_MEMZERO: case OP_VLOAD:
            case OP_EQ: case OP_NE: case OP_SLT: case OP_SLE: case OP_SGT: case OP_SGE:
            case OP_ULT: case OP_ULE: case OP_UGT: case OP_UGE:
                continue; /* addresses read through, written through or compared */
            case OP_STORE:
                root_escapes(i->b);
                continue;
            case OP_VSTORE:
                root_escapes(i->b);
                continue;
            case OP_COPY: case OP_PIN:
                continue;
            case OP_ADD: case OP_SUB:
                if (i->ty == IT_I64) {
                    u32 ra = root_of(i->a, 0), rb = root_of(i->b, 0);
                    if (root_of(v, 0) != v)
                        continue; /* an address in the same object */
                    if (i->op == OP_SUB && root_known(ra) && root_known(rb))
                        continue; /* the distance between two addresses is not an address */
                }
                break;
            }
            n = ir_opcount(f, v);
            for (k = 0; k < n; k++)
                root_escapes(*ir_opref(f, v, k));
        }
        if (bb->term == TERM_RET && bb->arg)
            root_escapes(bb->arg);
    }
    al_on = !al_deep;
}

static int opt_norestrict = -1;

/* 1: the address of root r is in an object that only addresses with this root reach. */
static int root_private(u32 r)
{
    const Ins *i = &f->ins[r];
    switch (i->op) {
    case OP_SLOT:
        return i->a < al_nslots && !al_slot_esc[i->a];
    case OP_PARAM:
        if (opt_norestrict < 0)
            opt_norestrict = getenv("MCC_NORESTRICT") != 0; /* restrict (and a record passed by value) says nothing */
        return (i->flags & PARAM_RESTRICT) && !opt_norestrict && r < al_n && !al_esc[r];
    case OP_CALL:
        return (i->flags & IF_FRESH) && r < al_n && !al_esc[r];
    }
    return 0;
}

/* 1: root r is a static object whose address is in no pointer (parse.c works that out for the whole unit before its
   functions are generated). Unlike root_private, a call may well write it: only pointers do not reach it. */
static int root_static(u32 r)
{
    const Ins *i = &f->ins[r];
    return i->op == OP_ADDR && opt_sym_private && i->a < opt_sym_private_n && opt_sym_private[i->a];
}

/* 1: addresses a and b are known to be in different objects. */
static int roots_apart(u32 a, u32 b)
{
    u32 ra, rb;
    const Ins *ia, *ib;
    int ka, kb;
    if (!al_on)
        return 0;
    ra = root_of(a, 0);
    rb = root_of(b, 0);
    if (al_deep) {
        al_on = 0;
        return 0;
    }
    if (ra == rb)
        return 0;
    ka = root_known(ra);
    kb = root_known(rb);
    if (!ka && !kb)
        return 0;
    if (!ka || !kb)
        return root_private(ka ? ra : rb) || root_static(ka ? ra : rb);
    ia = &f->ins[ra];
    ib = &f->ins[rb];
    if (ia->op == ib->op && (ia->op == OP_SLOT || ia->op == OP_ADDR))
        return ia->a != ib->a; /* (the same local or global at another offset is another value) */
    /* a kernel's parameter points to global memory, never into a __shared__ object (nwc's dconv staging reloaded its
       group-norm parameters after every shared store: 2x nvcc's global loads). MCC_NOSHAREDAPART: not concluded. */
    if (opt_dev_fn && opt_kernel && !opt_nosharedapart &&
        ((ia->op == OP_PARAM && ib->op == OP_ADDR && ptx_is_shared(ib->a)) || (ib->op == OP_PARAM && ia->op == OP_ADDR && ptx_is_shared(ia->a))))
        return 1;
    if ((ia->op == OP_PARAM && (ib->op == OP_PARAM || ib->op == OP_ADDR)) || (ib->op == OP_PARAM && ia->op == OP_ADDR))
        return root_private(ra) || root_private(rb) || root_static(ra) || root_static(rb); /* (root_private of a global is 0) */
    return 1; /* a local, a global, what a parameter points to, an allocation: no two of different kinds share
                 memory, nor do two allocations */
}

/* A call that is not known to leave memory alone may have written wherever an address that escaped points. */
static int call_spares(u32 addr)
{
    u32 r;
    if (!al_on)
        return 0;
    r = root_of(addr, 0);
    return !al_deep && root_private(r);
}

/* the kind of a load or store as may_alias and the table of known memory take it: with M_PUN if it is through a union */
#define AMEM(i) ((i)->mem | ((i)->flags & IF_PUN ? M_PUN : 0))

/* gvn, at a store: the instruction, so that two addresses from one base are told apart by what is assumed of their
   indices where it stands (offsets_apart, with the value ranges below) */
static u32 rg_at;
int ir_assumes;
static int rg_state; /* 0: not looked yet, 1: the facts are built, 2: the function assumes nothing */
static int offsets_apart(u32 a, u32 sa, u32 b, u32 sb);
static void range_free(void);

/* May an access of kind ma at address a overlap one of kind mb at b? 2: no, but by the rule of types alone. */
static int may_alias2(u32 a, int ma, u32 b, int mb)
{
    Ins *ia = &f->ins[a], *ib = &f->ins[b];
    int fa = ia->op == OP_SLOT || ia->op == OP_ADDR, fb = ib->op == OP_SLOT || ib->op == OP_ADDR;
    int pun = (ma | mb) & M_PUN; /* one of them is through a union or a may_alias type */
    u32 sa, sb;
    i64 oa, ob;
    ma &= ~M_PUN;
    mb &= ~M_PUN;
    sa = mem_size(ma);
    sb = mem_size(mb);
    if (a == b)
        return 1;
    if (fa && fb) {
        oa = (i32)ia->b;
        ob = (i32)ib->b;
        if (ia->op != ib->op || ia->a != ib->a)
            return 0;
        return oa < ob + (i64)sb && ob < oa + (i64)sa;
    }
    if (!fa && !fb && addr_base(a, &oa) == addr_base(b, &ob))
        return oa < ob + (i64)sb && ob < oa + (i64)sa;
    if (rg_at && offsets_apart(a, sa, b, sb))
        return 0;
    if (roots_apart(a, b))
        return 0;
    /* unrelated addresses: the language says objects are accessed through
       their own type (or as characters) */
    if (opt_strict_aliasing && !pun && mem_class(ma) != mem_class(mb) && mem_class(ma) && mem_class(mb))
        return 2;
    return 1;
}

static int may_alias(u32 a, int ma, u32 b, int mb)
{
    return may_alias2(a, ma, b, mb) == 1;
}

static void mem_kill(u32 addr, int mem)
{
    u32 k, n = 0;
    for (k = 0; k < nmem; k++) {
        int r = may_alias2(mem_tab[k].addr, mem_tab[k].mem, addr, mem);
        if (r == 1)
            continue;
        mem_tab[n] = mem_tab[k];
        if (r == 2)
            mem_tab[n].typed = 1;
        n++;
    }
    nmem = n;
}

/* After a call: what is known of memory the callee cannot reach stays known. */
/* After a call of a library function that writes nothing but errno (IF_NOWRITE): what is in a local or a named
   global other than errno itself is as it was. (ufsm's wind fixture: a getenv between two hypot calls of the same
   sums of a global made the second one a call again: 1.5 times clang's instructions in hypot and atan2.)
   MCC_NONOWRITE: such a call is like any other. */
static int opt_nonowrite = -1;

static int call_nowrite(const Ins *i)
{
    if (opt_nonowrite < 0)
        opt_nonowrite = getenv("MCC_NONOWRITE") != 0;
    return al_on && !opt_nonowrite && (i->flags & (IF_NOWRITE | IF_SRET | IF_ASM | IF_ATOMIC | IF_ALLOCA)) == IF_NOWRITE;
}

static int nowrite_spares(u32 addr)
{
    const Ins *r = &f->ins[root_of(addr, 0)];
    if (r->op == OP_SLOT)
        return 1;
    return r->op == OP_ADDR && opt_obj->syms[r->a].name && strcmp(intern_str(opt_obj->syms[r->a].name), "errno") != 0;
}

static void mem_kill_nowrite(void)
{
    u32 k, n = 0;
    for (k = 0; k < nmem; k++)
        if (nowrite_spares(mem_tab[k].addr))
            mem_tab[n++] = mem_tab[k];
    nmem = n;
}

static void mem_kill_call(void)
{
    u32 k, n = 0;
    for (k = 0; k < nmem; k++)
        if (call_spares(mem_tab[k].addr))
            mem_tab[n++] = mem_tab[k];
    nmem = n;
}

/* After a write of some length at addr (a block copied or cleared, a vector stored): what is in other objects stays
   known. */
static void mem_kill_object(u32 addr)
{
    u32 k, n = 0;
    for (k = 0; k < nmem; k++)
        if (roots_apart(mem_tab[k].addr, addr))
            mem_tab[n++] = mem_tab[k];
    nmem = n;
}

static void mem_add(u32 addr, int mem, u32 val, int from_store)
{
    MemEntry *e;
    if (nmem == MEM_CAP) {
        memmove(mem_tab, mem_tab + 1, (MEM_CAP - 1) * sizeof(MemEntry));
        nmem--;
    }
    e = &mem_tab[nmem++];
    e->addr = addr;
    e->val = val;
    e->join = 0;
    e->typed = 0;
    e->mem = (u8)mem;
    e->from_store = (u8)from_store;
}

/* What was known about memory at the end of each block already visited, by position in rpo: a block
   entered one way starts from what its predecessor knew, a block entered several ways from what all of
   them agree on. */
static MemEntry *out_tab;
static u32 *out_n;
static u32 out_cap;

/* Phis made by mem_phi, so that one is made once though many blocks carry the entry that asks for it. */
#define NMEMPHI 8
static struct {
    u32 join, addr, phi;
    u8 mem;
} mem_phis[NMEMPHI];
static u32 nmem_phis;

static MemEntry *out_find(u32 blk, u32 addr, int mem)
{
    MemEntry *t = out_tab + (size_t)rpo_num[blk] * MEM_CAP;
    u32 j;
    for (j = out_n[rpo_num[blk]]; j-- > 0;)
        if (t[j].addr == addr && t[j].mem == mem)
            return &t[j];
    return 0;
}

/* x86-64 host (with roots; MCC_NOMEMLOOP: off): the state of memory on entry to the head b of a loop, the k-th block in
   rpo. What the ways in from outside agree on is still so at every trip unless the loop writes there: its stores are
   looked at one by one, its calls spare what they cannot reach (call_spares). So a load inside a loop, or after it,
   of what was read or written before it is that value, even where licm may not move the load (one that not every
   trip runs). Without this a loop head started from nothing. (MCC_MEMLOOPALL: also values the loop does not use
   otherwise, see the end of mem_enter_loop; for measuring.) */
static int opt_nomemloop = -1;
static u32 *lp_mark, *lp_stack, lp_cap, lp_stamp;

/* mem_enter_loop: the entries (and their marks in used) that a store at addr (how = 0), a call (1) or a write of some
   length at addr (2) leaves known. */
static void mem_kill_used(u32 addr, int mem, int how, u8 *used)
{
    u32 j, n = 0;
    for (j = 0; j < nmem; j++) {
        const MemEntry *e = &mem_tab[j];
        int r = how == 0 ? may_alias2(e->addr, e->mem, addr, mem) : 0;
        if (how == 0 ? r == 1 : how == 1 ? !call_spares(e->addr) : how == 3 ? !nowrite_spares(e->addr) : !roots_apart(e->addr, addr))
            continue;
        used[n] = used[j];
        mem_tab[n] = *e;
        if (r == 2)
            mem_tab[n].typed = 1;
        n++;
    }
    nmem = n;
}

static void mem_enter_loop(u32 b, u32 k)
{
    Block *bb = &f->blk[b];
    u32 p, j, q = 0, sp = 0, nin = 0, v;
    u8 used[MEM_CAP];
    if (opt_nomemloop < 0)
        opt_nomemloop = getenv("MCC_NOMEMLOOP") != 0 ? 1 : getenv("MCC_MEMLOOPALL") != 0 ? 2 : 0;
    if (opt_nomemloop == 1 || !al_on)
        return;
    for (p = 0; p < bb->npreds; p++) {
        u32 r = rpo_num[bb->preds[p]];
        if (r == 0xffffffffU)
            return;
        if (r >= k) {
            if (!dominates(b, bb->preds[p]))
                return; /* (entered in the middle: not a loop with one head) */
        } else if (!nin++) {
            q = r;
        }
    }
    if (!nin || !out_n[q])
        return;
    /* what all the ways in agree on (no phi is made here: the ways back have no state yet) */
    for (j = 0; j < out_n[q]; j++) {
        MemEntry e = out_tab[(size_t)q * MEM_CAP + j];
        for (p = 0; p < bb->npreds; p++) {
            MemEntry *o;
            if (rpo_num[bb->preds[p]] >= k || rpo_num[bb->preds[p]] == q)
                continue;
            o = out_find(bb->preds[p], e.addr, e.mem);
            if (!o || o->val != e.val || o->join != e.join || o->from_store != e.from_store)
                break;
            e.typed |= o->typed;
        }
        if (p == bb->npreds)
            mem_tab[nmem++] = e;
    }
    if (!nmem)
        return;
    /* the blocks of the loop: those from which a way back is reached without passing b */
    if (lp_cap < f->nblk + 1) {
        lp_cap = f->nblk * 2 + 16;
        lp_mark = (u32 *)xrealloc(lp_mark, lp_cap * sizeof(u32));
        lp_stack = (u32 *)xrealloc(lp_stack, lp_cap * sizeof(u32));
        memset(lp_mark, 0, lp_cap * sizeof(u32));
        lp_stamp = 0;
    }
    if (++lp_stamp == 0) {
        memset(lp_mark, 0, lp_cap * sizeof(u32));
        lp_stamp = 1;
    }
    lp_mark[b] = lp_stamp;
    for (p = 0; p < bb->npreds; p++)
        if (rpo_num[bb->preds[p]] >= k && lp_mark[bb->preds[p]] != lp_stamp) {
            lp_mark[bb->preds[p]] = lp_stamp;
            lp_stack[sp++] = bb->preds[p];
        }
    while (sp) {
        Block *xb = &f->blk[lp_stack[--sp]];
        for (p = 0; p < xb->npreds; p++) {
            u32 x = xb->preds[p];
            if (x >= lp_cap || rpo_num[x] == 0xffffffffU) {
                nmem = 0; /* (not expected: a way into the loop that no path reaches) */
                return;
            }
            if (lp_mark[x] != lp_stamp) {
                lp_mark[x] = lp_stamp;
                lp_stack[sp++] = x;
            }
        }
    }
    for (j = 0; j < nmem; j++)
        used[j] = opt_nomemloop == 2 || (!mem_tab[j].join && !f->ins[mem_tab[j].val].blk);
    for (j = k; j < nrpo && nmem; j++) {
        u32 x = rpo[j], *ops, n, o;
        if (lp_mark[x] != lp_stamp)
            continue;
        for (p = 0; p < 2; p++)
            for (v = p ? f->blk[x].first : f->blk[x].phis; v && nmem; v = f->ins[v].next) {
                Ins *i = &f->ins[v];
                IR_OPS(f, i, ops, n);
                for (o = 0; o < n; o++) {
                    u32 a = ir_resolve(f, ops[o]), e;
                    for (e = 0; e < nmem; e++)
                        if (mem_tab[e].val == a)
                            used[e] = 1;
                }
            }
        if (f->blk[x].arg) {
            u32 a = ir_resolve(f, f->blk[x].arg), e;
            for (e = 0; e < nmem; e++)
                if (mem_tab[e].val == a)
                    used[e] = 1;
        }
        for (v = f->blk[x].first; v && nmem; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            switch (i->op) {
            case OP_STORE:
                mem_kill_used(ir_resolve(f, i->a), AMEM(i), 0, used); /* (gvn has not been here yet: the operand may be a copy) */
                break;
            case OP_CALL:
                if (opt_dev_fn && ptx_nowrite_call(f, v) && !getenv("MCC_NODEVPURE"))
                    break;
                if (!(i->flags & IF_PURE))
                    mem_kill_used(0, 0, call_nowrite(i) ? 3 : 1, used);
                break;
            case OP_XI:
                if (i->flags & XI_EFFECT)
                    mem_kill_used(0, 0, 1, used);
                break;
            case OP_VSTORE:
                if (i->c && root_known(root_of(i->c, 0)))
                    nmem = 0;
                else
                    mem_kill_used(ir_resolve(f, i->a), 0, 2, used);
                break;
            case OP_MEMCPY: case OP_MEMZERO:
                mem_kill_used(ir_resolve(f, i->a), 0, 2, used);
                break;
            }
        }
    }
    /* A value that the loop does not use otherwise would have to be kept through all of it, in a register that the
       loop may not have to spare: read from a stack slot it is no cheaper than read from where it is, and dearer
       where the read was part of another instruction (ufsm test_spatial_augment: +8 G instructions when every known
       value was kept). So only what the loop uses anyway stays known (and constants, which need no register). */
    for (j = 0, sp = 0; j < nmem; j++)
        if (used[j])
            mem_tab[sp++] = mem_tab[j];
    nmem = sp;
}

/* The state of memory on entry to block b, the k-th in rpo. */
static void mem_enter(u32 b, u32 k)
{
    Block *bb = &f->blk[b];
    MemEntry *t;
    u32 p, j, q;
    nmem = 0;
    if (!bb->npreds)
        return;
    for (p = 0; p < bb->npreds; p++)
        if (rpo_num[bb->preds[p]] >= k) {
            mem_enter_loop(b, k); /* a way in not yet visited (a loop), or one that cannot be reached */
            return;
        }
    q = rpo_num[bb->preds[0]];
    t = out_tab + (size_t)q * MEM_CAP;
    if (bb->npreds == 1) {
        nmem = out_n[q];
        memcpy(mem_tab, t, nmem * sizeof(MemEntry));
        return;
    }
    for (j = 0; j < out_n[q]; j++) {
        MemEntry e = t[j];
        int differ = 0;
        for (p = 1; p < bb->npreds; p++) {
            MemEntry *o = out_find(bb->preds[p], e.addr, e.mem);
            if (!o)
                break;
            if (o->val != e.val || o->join != e.join) {
                /* a phi of the values can stand for what is there, if they are plain values of one type
                   (a narrow stored value is not what a load would give) */
                if (o->join || e.join || f->ins[o->val].ty != f->ins[e.val].ty)
                    break;
                differ = 1;
            }
            e.from_store |= o->from_store;
            e.typed |= o->typed;
        }
        if (p < bb->npreds || (differ && e.from_store && (e.mem & ~M_PUN) < M_32))
            continue;
        if (differ) {
            e.join = b;
            e.val = 0;
        }
        mem_tab[nmem++] = e;
    }
}

/* The value of an entry whose block had different values coming in: a phi there, made when first asked
   for. Returns 0 if it is not of type ty. */
static u32 mem_phi(const MemEntry *e, int ty)
{
    Block *jb = &f->blk[e->join];
    u32 j, p, phi;
    for (j = 0; j < NMEMPHI && j < nmem_phis; j++)
        if (mem_phis[j].join == e->join && mem_phis[j].addr == e->addr && mem_phis[j].mem == e->mem)
            return f->ins[mem_phis[j].phi].ty == ty ? mem_phis[j].phi : 0;
    if (f->ins[out_find(jb->preds[0], e->addr, e->mem)->val].ty != ty)
        return 0;
    phi = ir_phi(f, e->join, ty);
    for (p = 0; p < jb->npreds; p++)
        f->xargs[f->ins[phi].a + p] = out_find(jb->preds[p], e->addr, e->mem)->val;
    j = nmem_phis++ % NMEMPHI;
    mem_phis[j].join = e->join;
    mem_phis[j].addr = e->addr;
    mem_phis[j].mem = e->mem;
    mem_phis[j].phi = phi;
    return phi;
}

/* What a branch already taken says about a value: in block blk and
   everything it dominates, x is known to be zero or known not to be. */
#define NFACTS 16
static struct {
    u32 x, blk;
    int nonzero;
} facts[NFACTS];
static u32 nfacts;

/* Reduces a condition to "x != 0" (returns 1) or "x == 0" (returns 0). */
static int cond_base(u32 c, u32 *x)
{
    int sense = 1;
    for (;;) {
        Ins *i = &f->ins[c];
        u64 z;
        if ((i->op != OP_EQ && i->op != OP_NE) || !ir_is_const(f, i->b, &z) || z != 0)
            break;
        if (i->op == OP_EQ)
            sense = !sense;
        c = i->a;
    }
    *x = c;
    return sense;
}

/* Device code: the same pure value worked out in two blocks neither of which comes before the other (the arms of
   per-channel conditions unrolled 48 times: conv_bwd_w_f8_k<1,6,...> loaded each GroupNorm parameter 96 times) is
   worked out once, at the end of the nearest block that comes before both, if what it reads is known there and
   that block is in no fewer loops than the two (a loop's head between them: the value stays where it is; moving
   things out of loops costs registers, see licm). MCC_NOHOIST: off. */
static u8 *hdr; /* device code: blocks a way back leads to */
static u32 hoist_depth = 4; /* (dominator-tree steps up from either block: 4 against 2, 8, any on the 161 kernels: 8 and more spill, MCC_HOISTD=N) */

static u32 hoist_to(u32 o, u32 a, u32 b)
{
    Ins *oi = &f->ins[o];
    u32 l = a, x, n, k, *p;
    if (oi->op == OP_ASMOUT || oi->op == OP_TLS || oi->op == OP_ISCONST || oi->op == OP_PHI || oi->op == OP_COPY ||
        oi->op == OP_PARAM || oi->ty == IT_V128)
        return 0;
    if (rpo_num[a] == 0xffffffffU || rpo_num[b] == 0xffffffffU)
        return 0;
    while (!dominates(l, b))
        l = idom[l];
    for (x = a, k = 0; x != l; x = idom[x], k++)
        if (hdr[x] || k >= hoist_depth)
            return 0;
    for (x = b, k = 0; x != l; x = idom[x], k++)
        if (hdr[x] || k >= hoist_depth)
            return 0;
    IR_OPS(f, oi, p, n);
    for (k = 0; k < n; k++) {
        Ins *q = &f->ins[p[k]];
        if (q->blk && !dominates(q->blk, l))
            return 0;
    }
    return l;
}

/* gvn: the pure calls seen (IF_PURE), the latest of each kind last */
#define PURE_CAP 64
static u32 pure_tab[PURE_CAP], npure;

static int pure_same(u32 x, u32 y)
{
    Ins *a = &f->ins[x], *b = &f->ins[y];
    u32 k;
    if (a->c != b->c || a->b != b->b || a->ty != b->ty || !b->blk)
        return 0;
    for (k = 0; k < a->b; k++)
        if (ir_resolve(f, f->xargs[a->a + k]) != ir_resolve(f, f->xargs[b->a + k]))
            return 0;
    return 1;
}

static u32 pure_find(u32 v)
{
    u32 k;
    for (k = npure; k-- > 0;)
        if (pure_same(v, pure_tab[k]))
            return pure_tab[k];
    return 0;
}

static void pure_add(u32 v)
{
    if (npure == PURE_CAP) {
        memmove(pure_tab, pure_tab + 1, (PURE_CAP - 1) * sizeof(u32));
        npure--;
    }
    pure_tab[npure++] = v;
}

static int opt_noselcse = -1;

/* ---- reads of threadIdx, blockIdx, blockDim, gridDim ----
   Device code: what one of them holds never changes in a kernel, so a read that an earlier one alike dominates is that
   one. mem_tab forgot it: a staging sequence of 35 loads and stores pushed %tid.x out of its 32 entries, so each
   element read it again, and each S2R ended own SASS's straight line there (ultra's f32 weight gradient: its loads went
   two at a time). MCC_NOSPCSE: off. */
#define SPLD_CAP 64
static u32 spld_tab[SPLD_CAP], spld_blk[SPLD_CAP], nspld;
static int opt_nospcse = -1;

static int spld_is(u32 v)
{
    Ins *i = &f->ins[v], *a;
    if (!opt_dev_fn || opt_nospcse || i->op != OP_LOAD)
        return 0;
    a = &f->ins[ir_resolve(f, i->a)];
    if (a->op != OP_ADDR || !opt_obj || !opt_obj->syms[a->a].name)
        return 0;
    {
        const char *n = intern_str(opt_obj->syms[a->a].name);
        return !strcmp(n, "threadIdx") || !strcmp(n, "blockIdx") || !strcmp(n, "blockDim") || !strcmp(n, "gridDim");
    }
}

static u32 spld_find(u32 v, u32 b)
{
    Ins *i = &f->ins[v], *a = &f->ins[ir_resolve(f, i->a)];
    u32 k;
    for (k = nspld; k-- > 0;) {
        Ins *j = &f->ins[spld_tab[k]], *ja;
        if (j->op != OP_LOAD || j->mem != i->mem || j->ty != i->ty)
            continue;
        ja = &f->ins[ir_resolve(f, j->a)];
        if (ja->op == OP_ADDR && ja->a == a->a && ja->b == a->b && dominates(spld_blk[k], b))
            return spld_tab[k];
    }
    return 0;
}

/* ---- a load made of the constants stored there ----
   A record of constants handed over by value: its fields are stored one by one (or eight bytes at a time, as a copy
   of a constant table's row is) and the function, once it is part of its caller, reads them back in other widths
   (two i32 stores and an i64 load; an i64 store and a load of the byte at +10). Each byte of the load is looked up
   in what gvn knows was stored last (mem_tab: an entry there has not been written over since); all found, in
   constants, the load is that number. MCC_NOCFWD: off. */
static int cf_key(u32 a, u32 *base, i64 *off)
{
    i64 o;
    Ins *i;
    a = addr_base(ir_resolve(f, a), &o);
    a = ir_resolve(f, a);
    i = &f->ins[a];
    *off = o;
    *base = a;
    if (i->op == OP_SLOT || i->op == OP_ADDR) {
        *off += (i64)(i32)i->b;
        *base = i->a;
        return i->op == OP_SLOT ? 1 : 2;
    }
    return 0;
}

/* the value a load v of the little-endian bytes `bits` gives, or 0 */
static u32 load_of_bits(u32 v, u64 bits)
{
    Ins *i = &f->ins[v];
    switch (i->mem) {
    case M_8S: bits = (u64)(i64)(i8)bits; break;
    case M_16S: bits = (u64)(i64)(i16)bits; break;
    case M_32: if (i->ty == IT_I64) bits = (u64)(i64)(i32)bits; break;
    default: break;
    }
    if (i->ty == IT_F32 || i->ty == IT_F64) {
        if ((i->ty == IT_F32) != (i->mem == M_F32) || (i->ty == IT_F64) != (i->mem == M_F64))
            return 0;
        return ir_fconst_bits(f, i->ty, bits);
    }
    if (i->ty == IT_I32 || i->ty == IT_I64) {
        if (i->mem == M_F32 || i->mem == M_F64)
            return 0;
        return ir_const(f, i->ty, i->ty == IT_I32 ? (u64)(u32)bits : bits);
    }
    return 0;
}

static u32 const_forward(u32 v)
{
    static int off = -1;
    Ins *i = &f->ins[v];
    u32 base, sz, k, j;
    i64 at;
    u64 bits = 0;
    int kind;
    if (off < 0)
        off = getenv("MCC_NOCFWD") != 0;
    if (off || i->mem > M_F64 || !nmem || (i->flags & 0x80))
        return 0;
    sz = M_SIZE(i->mem);
    kind = cf_key(i->a, &base, &at);
    for (k = 0; k < sz; k++) {
        for (j = nmem; j-- > 0;) {
            const MemEntry *e = &mem_tab[j];
            u32 eb, es;
            i64 eo;
            u64 c;
            int em = e->mem & ~M_PUN;
            if (em > M_F64 || cf_key(e->addr, &eb, &eo) != kind || eb != base)
                continue;
            es = M_SIZE(em);
            if (at + (i64)k < eo || at + (i64)k >= eo + (i64)es)
                continue;
            /* the last thing known of this byte */
            if (!e->from_store || e->join || !ir_is_const(f, ir_resolve(f, e->val), &c))
                return 0;
            /* ("*pi = 1; *pl = 0; return *(char *)pi;": the store through the long * is no store to an int, and
               the int is still known to be 1; the char that is read may be of either, and is the long's 0 when
               they are one place: gcc.dg/torture pr70484.c returned 1 at -O1 and up) */
            if (e->typed && (em != i->mem || (i->flags & IF_PUN)))
                return 0;
            bits |= ((c >> (8 * (u32)(at + (i64)k - eo))) & 0xff) << (8 * k);
            break;
        }
        if (j == 0xffffffffU)
            return 0;
    }
    return load_of_bits(v, bits);
}

static void gvn(void)
{
    u32 k, v, nx, n, j, mask;
    compute_dom();
    alias_prepare();
    rg_state = 0;
    rg_at = 0;
    hdr = 0;
    if (getenv("MCC_HOISTD"))
        hoist_depth = (u32)atoi(getenv("MCC_HOISTD"));
    if (opt_dev_fn && !opt_nohoist) {
        hdr = (u8 *)xmalloc(f->nblk + 1);
        memset(hdr, 0, f->nblk + 1);
        for (k = 0; k < nrpo; k++) {
            Block *bb = &f->blk[rpo[k]];
            for (j = 0; j < bb->npreds; j++)
                if (rpo_num[bb->preds[j]] != 0xffffffffU && dominates(rpo[k], bb->preds[j]))
                    hdr[rpo[k]] = 1;
        }
    }
    nfacts = 0;
    nmem_phis = 0;
    if (out_cap < nrpo) {
        out_cap = nrpo * 2;
        out_tab = (MemEntry *)xrealloc(out_tab, (size_t)out_cap * MEM_CAP * sizeof(MemEntry));
        out_n = (u32 *)xrealloc(out_n, out_cap * sizeof(u32));
    }
    n = 64;
    while (n < f->nins * 2)
        n *= 2;
    if (n > vn_size) {
        vn_size = n;
        vn_tab = (u32 *)xrealloc(vn_tab, vn_size * sizeof(u32));
    }
    memset(vn_tab, 0, n * sizeof(u32));
    mask = n - 1; /* only this much of the table is in use for this function */
    npure = 0;
    nspld = 0;
    if (opt_nospcse < 0)
        opt_nospcse = getenv("MCC_NOSPCSE") != 0;

    for (k = 0; k < nrpo; k++) {
        u32 b = rpo[k];
        Block *bb = &f->blk[b];
        u32 *link;
        /* what is known about memory survives into a block entered only
           from the block just processed */
        if (bb->npreds == 1) {
            Block *pb = &f->blk[bb->preds[0]];
            if (pb->term == TERM_BR && pb->succ[0] != pb->succ[1]) {
                u32 x;
                int sense = cond_base(pb->arg, &x);
                j = nfacts++ % NFACTS;
                facts[j].x = x;
                facts[j].blk = b;
                facts[j].nonzero = pb->succ[0] == b ? sense : !sense;
            }
        }
        if (!(k > 0 && bb->npreds == 1 && bb->preds[0] == rpo[k - 1]))
            mem_enter(b, k);
        /* phis whose arguments all agree are copies */
        link = &bb->phis;
        while ((v = *link) != 0) {
            Ins *i = &f->ins[v];
            u32 same = 0;
            for (j = 0; j < i->b; j++) {
                u32 a = ir_resolve(f, f->xargs[i->a + j]);
                f->xargs[i->a + j] = a;
                if (a == v || a == same)
                    continue;
                if (same) {
                    same = 0xffffffffU;
                    break;
                }
                same = a;
            }
            if (same && same != 0xffffffffU) {
                *link = i->next;
                i->op = OP_COPY;
                f->copies = 1;
                i->a = same;
                i->blk = 0;
                continue;
            }
            link = &i->next;
        }
        for (v = bb->first; v; v = nx) {
            Ins *i = &f->ins[v];
            u32 r, h, n0;
            nx = i->next;
            {
                u32 *ops;
                IR_OPS(f, i, ops, n);
                if (i->op == OP_CALL)
                    i->c = ir_resolve(f, i->c);
                for (j = 0; j < n; j++)
                    while (f->ins[ops[j]].op == OP_COPY)
                        ops[j] = f->ins[ops[j]].a;
            }
            switch (i->op) {
            case OP_LOAD:
                if (spld_is(v)) {
                    u32 o = spld_find(v, b);
                    if (o) {
                        ir_replace(f, v, o);
                        continue;
                    }
                    if (nspld < SPLD_CAP)
                        spld_blk[nspld] = b, spld_tab[nspld++] = v;
                }
                for (j = nmem; j-- > 0;) {
                    MemEntry *e = &mem_tab[j];
                    if (e->addr != i->a)
                        continue;
                    if ((e->mem & ~M_PUN) != i->mem || (e->typed && (i->flags & IF_PUN)))
                        break;
                    if (e->join) {
                        u32 phi = mem_phi(e, i->ty);
                        if (!phi)
                            break;
                        i = &f->ins[v]; /* the instruction array may have moved */
                        e->val = phi;
                        e->join = 0;
                    }
                    if ((!e->from_store || i->mem >= M_32) && f->ins[e->val].ty == i->ty) {
                        ir_replace(f, v, e->val);
                        v = 0;
                        /* (used again: the last the table lets go when it is full - nwc's dconv staging loads one
                           channel's group-norm parameters for 32 elements, each also loading and storing its own) */
                        if (opt_nomemlru < 0)
                            opt_nomemlru = getenv("MCC_NOMEMLRU") != 0;
                        if (j + 1 < nmem && !opt_nomemlru) {
                            MemEntry t = *e;
                            memmove(mem_tab + j, mem_tab + j + 1, (nmem - j - 1) * sizeof(MemEntry));
                            mem_tab[nmem - 1] = t;
                        }
                    }
                    break;
                }
                if (v) {
                    u32 cv = const_forward(v);
                    if (cv) {
                        ir_replace(f, v, cv);
                        continue;
                    }
                    i = &f->ins[v];
                }
                if (v)
                    mem_add(i->a, AMEM(i), v, 0);
                continue;
            case OP_STORE:
                rg_at = v;
                mem_kill(i->a, AMEM(i));
                rg_at = 0;
                mem_add(i->a, AMEM(i), i->b, 1);
                continue;
            case OP_CALL:
                if (i->flags & IF_PURE) {
                    /* a math function of its arguments: memory is as it was, and an earlier call alike that
                       dominates this one gave the same value */
                    u32 o = pure_find(v);
                    if (o && dominates(f->ins[o].blk, b))
                        ir_replace(f, v, o);
                    else
                        pure_add(v);
                    continue;
                }
                if (opt_dev_fn && ptx_nowrite_call(f, v) && !getenv("MCC_NODEVPURE"))
                    continue; /* (device code: an instruction of arithmetic, ex2.approx or fma: memory is as it was) */
                /* (device code: inline PTX of arithmetic alone, no memory operand - nwc's cvt.rn.bf16x2 packing between its
                   staging elements, after which their group-norm parameters were loaded again. MCC_NOASMMEM: not) */
                if (opt_noasmmem < 0)
                    opt_noasmmem = getenv("MCC_NOASMMEM") != 0;
                if (opt_dev_fn && (i->flags & IF_ASM) && !opt_noasmmem && asm_arith(v))
                    continue;
                if (call_nowrite(i))
                    mem_kill_nowrite();
                else
                    mem_kill_call();
                continue;
            case OP_VSTORE:
                if (i->c && (!al_on || root_known(root_of(i->c, 0)))) { /* (the address is a + c: a is taken for the pointer) */
                    nmem = 0;
                    continue;
                }
                mem_kill_object(i->a);
                continue;
            case OP_MEMCPY:
            case OP_MEMZERO:
                mem_kill_object(i->a);
                continue;
            case OP_XI:
                if (i->flags & XI_EFFECT)
                    mem_kill_call();
                continue;
            case OP_SELECT: {
                u64 cv;
                if (ir_is_const(f, i->a, &cv)) {
                    ir_replace(f, v, cv ? i->b : i->c);
                } else if (select_same(f, v)) {
                    ir_replace(f, v, select_same(f, v));
                } else if (i->b == i->c) {
                    ir_replace(f, v, i->b);
                } else if (i->ty == IT_I32 && ir_is_bool(f, i->a, 3)) {
                    /* truth values: c ? 1 : x is c | x, and c ? x : 0 is c & x */
                    if (ir_is_const(f, i->b, &cv) && cv == 1 && ir_is_bool(f, i->c, 3)) {
                        i->op = OP_OR;
                        i->b = i->c;
                        i->c = 0;
                        break;
                    }
                    if (ir_is_const(f, i->c, &cv) && cv == 0 && ir_is_bool(f, i->b, 3)) {
                        i->op = OP_AND;
                        i->c = 0;
                        break;
                    }
                }
                if (opt_dev_fn && !opt_noselk && f->ins[v].op == OP_SELECT && (i->ty == IT_I32 || i->ty == IT_I64)) {
                    /* device code: c ? x + j : x + k is (x + (c ? j - k : 0)) + k, where the choice is one that
                       others like it share and the constant goes into an address */
                    Ins *ab = &f->ins[i->b], *ac = &f->ins[i->c];
                    u32 xb = i->b, xc = i->c;
                    u64 kb = 0, kc = 0;
                    if (ab->op == OP_ADD && ir_is_const(f, ab->b, &kb))
                        xb = ab->a;
                    if (ac->op == OP_ADD && ir_is_const(f, ac->b, &kc))
                        xc = ac->a;
                    if (xb == xc && kb != kc) {
                        int ty = i->ty;
                        u32 ia = i->a, kd = ir_const(f, ty, kb - kc); /* (i->a read first: see range_apply) */
                        u32 sel = ir_raw(f, OP_SELECT, ty, ia, kd), sum;
                        {
                            u32 z0 = ir_const(f, ty, 0);
                            f->ins[sel].c = z0;
                        }
                        ir_insert_before(f, v, sel);
                        sum = ir_raw(f, OP_ADD, ty, xb, sel);
                        ir_insert_before(f, v, sum);
                        i = &f->ins[v];
                        if (kc) {
                            i->op = OP_ADD;
                            i->a = sum;
                            {
                                u32 kv = ir_const(f, ty, kc);
                                i = &f->ins[v];
                                i->b = kv;
                            }
                            i->c = 0;
                        } else {
                            ir_replace(f, v, sum);
                        }
                        continue;
                    }
                    goto number;
                }
                /* x86-64 host: a choice made twice from the same test and values is one (the argument of a min / max
                   macro, itself a ?:, is written out in both the comparison and the result: fit_vox2's
                   FIT_IMIN (x, n - 2 < 0 ? 0 : n - 2) computed its clamp twice). MCC_NOSELCSE: off. */
                if (opt_noselcse < 0)
                    opt_noselcse = getenv("MCC_NOSELCSE") != 0;
                if (!opt_dev_fn && !opt_cuda && opt_arch == ARCH_X64 && !opt_noselcse && f->ins[v].op == OP_SELECT &&
                    f->ins[v].ty != IT_V128)
                    goto number;
                continue;
            }
            }
            if (i->op == OP_VSPLAT)
                goto number;
            if (!(i->op >= OP_ADD && i->op <= OP_ASMOUT))
                continue;
            n0 = f->nins;
            r = ir_fold_at(f, v);
            i = &f->ins[v]; /* the instruction array may have moved */
            if (r) {
                u32 k;
                ir_replace(f, v, r);
                /* what the folder made stands where v stood and is numbered next: it may be a value that
                   there is already */
                for (k = n0; k < f->nins; k++)
                    if (f->ins[k].blk == b && f->ins[k].op >= OP_ADD && f->ins[k].op <= OP_ASMOUT) {
                        nx = k;
                        break;
                    }
                continue;
            }
            /* device code: an integer division never traps on a GPU (by zero it gives some value), so equal ones are one
               (conv_bwd_w_f8_k<1,6,...>: the GroupNorm slab row, a division by a parameter, done for each of 48
               channels and 2 planes). MCC_NODIVCSE: as on the host */
            if (!is_pure(i->op) && !(opt_dev_fn && !opt_nodivcse && i->op >= OP_SDIV && i->op <= OP_UREM))
                continue;
        number:
            i = &f->ins[v];
            h = ((i->a + (i->op == OP_SELECT ? i->c * 31U : 0)) * 2654435761U ^ i->b * 40503U ^ ((u32)i->op << 8 | i->ty)) & mask;
            for (;;) {
                u32 o = vn_tab[h];
                Ins *oi = &f->ins[o];
                if (!o) {
                    vn_tab[h] = v;
                    break;
                }
                if (oi->op == i->op && oi->ty == i->ty && oi->a == i->a && oi->b == i->b &&
                    (i->op != OP_SELECT || oi->c == i->c) && oi->mem == i->mem) { /* (vectors: mem = lane kind) */
                    u32 l;
                    if (oi->blk && dominates(oi->blk, b))
                        ir_replace(f, v, o);
                    else if (hdr && oi->blk && (l = hoist_to(o, oi->blk, b)) != 0) {
                        ir_remove(f, o);
                        ir_append(f, l, o);
                        ir_replace(f, v, o);
                        oi = &f->ins[o];
                    } else
                        vn_tab[h] = v; /* the older one is out of scope here */
                    break;
                }
                h = (h + 1) & mask;
            }
        }
        if (bb->arg)
            bb->arg = ir_resolve(f, bb->arg);
        if (bb->term == TERM_BR && nfacts) {
            /* a test whose outcome an earlier branch settled */
            u32 x;
            int sense = cond_base(bb->arg, &x);
            for (j = 0; j < NFACTS && j < nfacts; j++)
                if (facts[j].x == x && dominates(facts[j].blk, b)) {
                    bb->arg = ir_const(f, IT_I32, (u64)(facts[j].nonzero == sense));
                    break;
                }
        }
        out_n[k] = nmem;
        memcpy(out_tab + (size_t)k * MEM_CAP, mem_tab, nmem * sizeof(MemEntry));
    }
    /* Every block was visited after the blocks that dominate it, and its
       operands were resolved then; only phi operands can still name a value
       that was replaced later. Blocks that were not visited at all (dead
       ones that still hold code) need the full pass. */
    for (k = 1; k < f->nblk; k++)
        if (rpo_num[k] == 0xffffffffU && (f->blk[k].first || f->blk[k].phis || f->blk[k].arg))
            break;
    if (k < f->nblk) {
        ir_resolve_all(f);
    } else {
        for (k = 0; k < nrpo; k++)
            for (v = f->blk[rpo[k]].phis; v; v = f->ins[v].next) {
                Ins *i = &f->ins[v];
                for (j = 0; j < i->b; j++)
                    f->xargs[i->a + j] = ir_resolve(f, f->xargs[i->a + j]);
            }
        f->copies = 0;
    }
    free(hdr);
    hdr = 0;
    if (rg_state == 1)
        range_free();
    rg_state = 0;
}

/* ---- control-flow simplification ---- */

static void unlink_phi(u32 blk, u32 phi, u32 with)
{
    u32 *link = &f->blk[blk].phis;
    while (*link != phi)
        link = &f->ins[*link].next;
    *link = f->ins[phi].next;
    /* a phi left depending only on itself is in a loop that can no longer
       be entered: any value will do */
    if (ir_resolve(f, with) == phi) {
        int ty = f->ins[phi].ty;
        with = ty == IT_F32 || ty == IT_F64 ? ir_fconst(f, ty, 0.0) : ir_const(f, ty, 0);
    }
    f->ins[phi].op = OP_COPY;
    f->copies = 1;
    f->ins[phi].a = with;
    f->ins[phi].blk = 0;
}

/* Removes predecessor number k of block b, with its phi arguments. */
static void remove_pred(u32 b, u32 k)
{
    Block *bb = &f->blk[b];
    u32 v, j, nx;
    for (v = bb->phis; v; v = nx) {
        Ins *i = &f->ins[v];
        nx = i->next;
        for (j = k; j + 1 < i->b; j++)
            f->xargs[i->a + j] = f->xargs[i->a + j + 1];
        i->b--;
        if (i->b == 1)
            unlink_phi(b, v, ir_resolve(f, f->xargs[i->a]));
    }
    for (j = k; j + 1 < bb->npreds; j++)
        bb->preds[j] = bb->preds[j + 1];
    bb->npreds--;
}

static u32 pred_index(u32 b, u32 p)
{
    Block *bb = &f->blk[b];
    u32 k;
    for (k = 0; k < bb->npreds; k++)
        if (bb->preds[k] == p)
            return k;
    return 0xffffffffU;
}

/* Removes the edge from..to, deleting whatever becomes unreachable. */
static void remove_edge(u32 from, u32 to)
{
    u32 k = pred_index(to, from);
    Block *tb = &f->blk[to];
    if (k == 0xffffffffU)
        return;
    remove_pred(to, k);
    if (tb->npreds == 0 && to != 1) {
        u32 n = nsuccs(tb), s0 = tb->succ[0], s1 = tb->succ[1], v, nx;
        for (v = tb->first; v; v = nx) {
            nx = f->ins[v].next;
            f->ins[v].blk = 0;
            f->ins[v].prev = f->ins[v].next = 0;
        }
        tb->first = tb->last = 0;
        tb->term = TERM_NONE;
        tb->arg = 0;
        if (n >= 1)
            remove_edge(to, s0);
        if (n == 2)
            remove_edge(to, s1);
    }
}

/* Empties the blocks that cannot be reached from the entry and takes them out of the predecessors of what they
   led to. Statements in an expression that is not evaluated ("0 ? 1 : ({ if (x) y = 1; 2; })") leave such blocks,
   the last of them with no terminator; they have predecessors (each other), so nothing else takes them for dead. */
static void drop_unreachable(void)
{
    u8 *seen = (u8 *)xmalloc(f->nblk + 1);
    u32 *stack = (u32 *)xmalloc((f->nblk + 1) * sizeof(u32));
    u32 sp = 0, b, k, v, nx;
    memset(seen, 0, f->nblk + 1);
    seen[1] = 1;
    stack[sp++] = 1;
    while (sp) {
        Block *bb = &f->blk[stack[--sp]];
        for (k = 0; k < nsuccs(bb); k++)
            if (!seen[bb->succ[k]]) {
                seen[bb->succ[k]] = 1;
                stack[sp++] = bb->succ[k];
            }
    }
    for (b = 2; b < f->nblk; b++) {
        Block *bb = &f->blk[b];
        if (seen[b])
            continue;
        for (k = 0; k < nsuccs(bb); k++)
            if (seen[bb->succ[k]] && (k == 0 || bb->succ[1] != bb->succ[0])) {
                u32 p;
                while ((p = pred_index(bb->succ[k], b)) != 0xffffffffU)
                    remove_pred(bb->succ[k], p);
            }
    }
    for (b = 2; b < f->nblk; b++) {
        Block *bb = &f->blk[b];
        if (seen[b] || (bb->term == TERM_NONE && !bb->npreds && !bb->first && !bb->phis))
            continue;
        for (v = bb->phis; v; v = nx) {
            nx = f->ins[v].next;
            f->ins[v].blk = 0;
            f->ins[v].prev = f->ins[v].next = 0;
        }
        for (v = bb->first; v; v = nx) {
            nx = f->ins[v].next;
            f->ins[v].blk = 0;
            f->ins[v].prev = f->ins[v].next = 0;
        }
        bb->phis = bb->first = bb->last = 0;
        bb->term = TERM_NONE;
        bb->arg = 0;
        bb->npreds = 0;
    }
    free(stack);
    free(seen);
}

/* Device code: is the assembly statement of the call v arithmetic on registers alone (a conversion, an
   approximated function, a shift), which can be done where its result is not wanted? */
static int asm_arith(u32 v)
{
    static const char *const ok[] = {"tanh.", "ex2.", "lg2.", "rcp.", "sqrt.", "rsqrt.", "sin.", "cos.", "fma.", "cvt.",
                                     "min.", "max.", "abs.", "neg.", "popc.", "clz.", "bfind.", "brev.", "shf.",
                                     "mul.", "mad.", "add.", "sub.", "and.", "or.", "xor.", "shl.", "shr.", "mov.",
                                     "selp.", "setp.", "prmt.", ".reg "};
    u64 idx;
    const char *t;
    u32 k;
    if (!ir_is_const(f, f->ins[v].c, &idx) || !asm_stmts[idx].dev)
        return 0;
    t = asm_stmts[idx].tmpl;
    if (strchr(t, '['))
        return 0; /* memory */
    for (;;) {
        while (*t == ' ' || *t == '\t' || *t == '\n' || *t == '{' || *t == '}' || *t == ';')
            t++;
        if (!*t)
            return 1;
        for (k = 0; k < sizeof ok / sizeof ok[0] && strncmp(t, ok[k], strlen(ok[k])); k++)
            ;
        if (k == sizeof ok / sizeof ok[0])
            return 0;
        while (*t && *t != ';')
            t++;
    }
}

/* one MUFU instruction (tanh.approx and the like: ufsm act_ab's SiLU behind its "if (!G)"): taken at the default MCC_IFC; the
   rest of asm_arith only above it (MCC_IFC 12 / 24 cost spills in lp_s2) */
static int asm_mufu(u32 v)
{
    static const char *const ok[] = {"tanh.", "ex2.", "lg2.", "rcp.", "sqrt.", "rsqrt.", "sin.", "cos."};
    u64 idx;
    const char *t;
    u32 k;
    if (!ir_is_const(f, f->ins[v].c, &idx) || !asm_stmts[idx].dev)
        return 0;
    for (t = asm_stmts[idx].tmpl; *t == ' ' || *t == '\t' || *t == '\n'; t++)
        ;
    for (k = 0; k < sizeof ok / sizeof ok[0]; k++)
        if (!strncmp(t, ok[k], strlen(ok[k])))
            return !strchr(strchr(t, ';') ? strchr(t, ';') + 1 : t + strlen(t), ';') && !strchr(t, '{');
    return 0;
}

/* Device code: can value v differ between the threads of a warp? Not if it is made of constants, the kernel's
   parameters, the block's own numbers and what is loaded from addresses made of those; a thread's number, what is loaded
   from an address that differs, and the result of a call can. A value that goes round a loop is taken not to (the
   threads of a warp mostly go round together), and so is one too deep to follow.
   A branch that the threads of a warp take differently costs them both arms, one after the other, and the turns; one
   they all take the same way costs the arm taken. So the arms of the first kind are worth more instructions done in
   vain: 12 (MCC_IFCV=n; MCC_NOIFCV: as the others, MCC_IFC=n, 6). On an RTX 3070: a kernel of 32 rounds of if / else if
   on loaded bits 386 -> 269 us (nvcc 338); ufsm's weight gradients -3 %, conv_fwd_f4u_k -12 %, nothing over +1.3 % in
   135 timings. Not where the test is against 0 (ifc_limit): those arms, done unasked, were -24 % in ufsm's 2:4 sparse
   and wide forward kernels and +20 to +46 % in its stride-2 backward and one fused-up shape, as the data has zeros
   (MCC_IFCVZ: them too). MCC_IFCLOG lists the arms the larger limit takes. */
static u32 *vary_seen, vary_stamp, vary_cap;
static int ifc_lim;
static u32 vary_why, ifc_cond; /* (MCC_IFCLOG: the value that made the condition one that varies; the condition) */

static int varies(u32 v, int depth)
{
    Ins *i;
    u32 k, n;
    v = ir_resolve(f, v);
    i = &f->ins[v];
    if (!v || depth > 24)
        return 0;
    switch (i->op) {
    case OP_CONST: case OP_FCONST: case OP_ADDR: case OP_SLOT: case OP_PARAM:
        return 0;
    case OP_CALL: case OP_ASMOUT: case OP_XI:
        vary_why = v;
        return 1;
    case OP_LOAD:
        if (f->ins[ir_resolve(f, i->a)].op == OP_ADDR) {
            if (ptx_special(f->ins[ir_resolve(f, i->a)].a) == 0)
                vary_why = v;
            return ptx_special(f->ins[ir_resolve(f, i->a)].a) == 0;
        }
        return varies(i->a, depth + 1);
    case OP_PHI:
        if (v < vary_cap) {
            if (vary_seen[v] == vary_stamp)
                return 0;
            vary_seen[v] = vary_stamp;
        }
        for (k = 0; k < i->b; k++)
            if (varies(f->xargs[i->a + k], depth + 1))
                return 1;
        return 0;
    default:
        break;
    }
    n = ir_opcount(f, v);
    for (k = 0; k < n; k++)
        if (varies(*ir_opref(f, v, k), depth + 1))
            return 1;
    return 0;
}

/* The most instructions an arm of the branch on c may hold and still be done unasked (cheap_block's ifc_lim). */
static void ifc_limit(u32 c)
{
    static int ifcv = -1;
    if (ifcv < 0)
        ifcv = getenv("MCC_NOIFCV") ? 0 : getenv("MCC_IFCV") ? atoi(getenv("MCC_IFCV")) : 12;
    ifc_lim = opt_ifc;
    if (!opt_dev_fn || ifcv <= opt_ifc)
        return;
    if (vary_cap < f->nins) {
        vary_cap = f->nins + 1024;
        vary_seen = (u32 *)xrealloc(vary_seen, vary_cap * sizeof(u32));
        memset(vary_seen, 0, vary_cap * sizeof(u32));
        vary_stamp = 0;
    }
    vary_stamp++;
    vary_why = 0;
    ifc_cond = c;
    {
        /* "if (x != 0)" around work is the source saying that x is often 0 and the work worth skipping (a weight of a
           sparse layer, a code of an empty cell): left a branch */
        Ins *ci = &f->ins[ir_resolve(f, c)];
        u64 k = 1;
        if (!getenv("MCC_IFCVZ") && (!(ci->op >= OP_EQ && ci->op <= OP_FGE) || ((ci->op == OP_NE || ci->op == OP_EQ) && ir_is_const(f, ci->b, &k) && k == 0))) {
            /* (but a bit of a word, "if (v & 1)", is a test like any other) */
            Ins *xi = ci->op >= OP_EQ && ci->op <= OP_FGE ? &f->ins[ir_resolve(f, ci->a)] : ci;
            if (getenv("MCC_NOIFCVBIT") || xi->op != OP_AND || !ir_is_const(f, xi->b, &k))
                return;
        }
    }
    if (varies(c, 0))
        ifc_lim = ifcv;
}

static int opt_ifcsh = -1;
/* Is block b empty, or one or two instructions that are safe and cheap to
   execute unconditionally? */
static int cheap_block1(u32 b, u32 *np);
static int cheap_block(u32 b)
{
    u32 n = 0;
    int r = cheap_block1(b, &n);
    if (r && opt_dev_fn && n > (u32)opt_ifc && getenv("MCC_IFCLOG")) {
        const char *file = "?", *wfile = "?";
        u32 line = 0, col = 0, wline = 0, v = f->blk[b].first;
        if (v && f->ins[v].loc)
            loc_decode(f->ins[v].loc, &file, &line, &col);
        if (vary_why && f->ins[vary_why].loc)
            loc_decode(f->ins[vary_why].loc, &wfile, &wline, &col);
        fprintf(stderr, "ifcv: %s: arm of %lu instructions at %s:%lu; cond op %d(%d,%d) varies by op %d at %s:%lu; ops", f->name ? f->name : "?",
                (unsigned long)n, file, (unsigned long)line, (int)f->ins[ir_resolve(f, ifc_cond)].op,
                (int)f->ins[ir_resolve(f, f->ins[ir_resolve(f, ifc_cond)].a)].op, (int)f->ins[ir_resolve(f, f->ins[ir_resolve(f, ifc_cond)].b)].op,
                (int)f->ins[vary_why].op, wfile, (unsigned long)wline);
        for (; v; v = f->ins[v].next)
            fprintf(stderr, " %d", (int)f->ins[v].op);
        fprintf(stderr, "\n");
    }
    return r;
}

static int cheap_block1(u32 b, u32 *np)
{
    u32 v, n = 0;
    for (v = f->blk[b].first; v; v = f->ins[v].next) {
        int op = f->ins[v].op;
        if (opt_dev_fn && !getenv("MCC_NOIFC")) {
            /* device code: a branch costs more than a few instructions done in vain, and one that the threads
               of a warp take differently makes them take turns (MCC_IFC=n: how many instructions) */
            if (op == OP_ASMOUT)
                continue;
            if (op == OP_CALL && (f->ins[v].flags & IF_ASM) && (opt_ifc > 6 || (!opt_noifasm && asm_mufu(v))) && asm_arith(v)) {
                if ((n += 2) > (u32)ifc_lim)
                    return 0;
                continue;
            }
            if (op == OP_CALL && !opt_noifcall && ptx_pure_call(f, v)) {
                if (++n > (u32)ifc_lim)
                    return 0;
                continue;
            }
            if (op >= OP_SDIV && op <= OP_UREM && !opt_nodivcse) {
                /* (an integer division does not trap on a GPU: done in vain it costs time only, about 4 instructions
                   by a constant, a dozen by a value; gn_row's slab row behind its "if (!gp.ns)") */
                if ((n += 4) > (u32)ifc_lim)
                    return 0;
                continue;
            }
            if ((!is_pure(op) && (op != OP_SELECT || opt_noifcall)) || op == OP_FDIV || ++n > (u32)ifc_lim)
                return 0;
            continue;
        }
        /* -O3: a little more, so that the vectoriser finds the loop's choices as selects (clamps and the like) */
        if (opt_level >= 3 && !opt_size) {
            if (!(is_pure(op) || op == OP_SELECT) || op == OP_FDIV || op == OP_SDIV || op == OP_UDIV || op == OP_SREM || op == OP_UREM || ++n > 4)
                return 0;
            continue;
        }
        if (!is_pure(op) || op == OP_MUL || (op >= OP_FADD && op <= OP_FDIV) || ++n > 2)
            return 0;
    }
    *np = n;
    return 1;
}

/* -O3: the two arms of the branch at the end of b (each reached only from b) start with the same computation, as
   (c ? a[i] : 1 - a[i]) reads a[i] in both: it moves up into b, once. What moves is an instruction at the start of
   the first arm that the second computes from the same values before it stores or calls anything, so both paths
   did it at that point anyway (a load included). The arms then are often cheap enough to become selects. */
static int hoist_arms(u32 b)
{
    u32 t = f->blk[b].succ[0], e = f->blk[b].succ[1], x, y, k, n = 0;
    if (t == e || t == b || e == b || f->blk[t].npreds != 1 || f->blk[e].npreds != 1 || f->blk[t].phis || f->blk[e].phis)
        return 0;
    while ((x = f->blk[t].first) != 0 && n < 16) {
        Ins *xi = &f->ins[x];
        u32 nx = ir_opcount(f, x);
        if (!(is_pure(xi->op) || xi->op == OP_SELECT || xi->op == OP_LOAD) || nx > 3)
            break;
        for (y = f->blk[e].first; y; y = f->ins[y].next) {
            Ins *yi = &f->ins[y];
            if (yi->op == OP_STORE || yi->op == OP_CALL || yi->op == OP_XI || !(is_pure(yi->op) || yi->op == OP_SELECT || yi->op == OP_LOAD))
                break; /* (a load past this may see another value) */
            if (yi->op != xi->op || yi->ty != xi->ty || yi->mem != xi->mem || yi->flags != xi->flags)
                continue;
            for (k = 0; k < nx && ir_resolve(f, *ir_opref(f, x, k)) == ir_resolve(f, *ir_opref(f, y, k)); k++)
                ;
            if (k == nx)
                break;
        }
        if (!y || f->ins[y].op != xi->op)
            break;
        ir_remove(f, x);
        ir_append(f, b, x);
        ir_replace(f, y, x);
        n++;
    }
    return n != 0;
}

/* Is what block b computes before its branch little, and safe to compute when the branch is not reached? */
static int chain_block(u32 b)
{
    u32 v, n = 0;
    for (v = f->blk[b].first; v; v = f->ins[v].next) {
        int op = f->ins[v].op;
        if (!is_pure(op) || op == OP_FDIV || ++n > 4)
            return 0;
    }
    return 1;
}

/* A block with nothing but phis and a jump to a block that merges again:
   its predecessors can go there directly. This needs the block not to
   dominate its successor, for then its phis have no use but the successor's
   phis. The dominator tree must be current (taking such a block out does
   not change who dominates whom among the rest). */
static int forward_phi_blocks(void)
{
    u32 b, v, k;
    int changed = 0, again;
    do {
        again = 0;
        for (b = 2; b < f->nblk && b < cap_blocks; b++) {
            Block *bb = &f->blk[b];
            u32 s = bb->succ[0], bi, j, q;
            int ok = 1;
            if (bb->term != TERM_JMP || bb->first || !bb->phis || s == b || rpo_num[b] == 0xffffffffU ||
                s >= cap_blocks || rpo_num[s] == 0xffffffffU || f->blk[s].npreds < 2 || !bb->npreds || dominates(b, s))
                continue;
            for (k = 0; k < bb->npreds && ok; k++) {
                q = bb->preds[k];
                if (q == b || q == s || pred_index(s, q) != 0xffffffffU)
                    ok = 0;
                for (j = 0; j < k; j++)
                    if (bb->preds[j] == q)
                        ok = 0;
            }
            if (!ok)
                continue;
            bi = pred_index(s, b);
            for (k = 0; k < bb->npreds; k++) {
                q = bb->preds[k];
                for (v = f->blk[s].phis; v; v = f->ins[v].next) {
                    u32 val = ir_resolve(f, f->xargs[f->ins[v].a + bi]);
                    if (f->ins[val].op == OP_PHI && f->ins[val].blk == b)
                        val = ir_resolve(f, f->xargs[f->ins[val].a + k]);
                    ir_phi_add_arg(f, v, val);
                }
                for (j = 0; j < 2; j++)
                    if (f->blk[q].succ[j] == b && (j == 0 || f->blk[q].term == TERM_BR))
                        f->blk[q].succ[j] = s;
                ir_add_pred(f, s, q);
            }
            remove_pred(s, bi);
            bb = &f->blk[b];
            for (v = bb->phis; v; v = f->ins[v].next)
                f->ins[v].op = OP_NOP;
            bb->phis = 0;
            bb->term = TERM_NONE;
            bb->npreds = 0;
            again = changed = 1;
        }
    } while (again);
    return changed;
}

/* Jump threading through a block whose branch the incoming values decide. The test of an inlined function that
   returns a truth value (if (!get(&r, n, &v)) ...: the callee's returns meet in a phi of constants) is the case:
   each predecessor of block B knows which way B's branch goes, so it goes there directly, and B (phis, a few pure
   instructions, the branch) disappears. Values B defines are used only in B, or (its phis) where its successors
   dominate, which get them through a new phi of the predecessors that now come to them (or the one value when one
   does), or as the arguments of the successors' own phis on B's edge. Not for a loop's head. MCC_NOJT: off.
   Device code too (and the host code of .cu units): ufsm's volcomp GPU decoder (k_entropy: a bit reader's
   gbr_get(...) inlined some 8 times per token) kept each call's success as a 0 / 1 value, a convergence region and
   a test of it; threaded, sm_86: 88.0 -> 61.1 ms over 64 real chunks (nvcc 68.6), the same bytes. MCC_NOJTDEV: host only. */
static int opt_nojt = -1;
static int opt_nojtdev = -1;

static int jt_eval(int op, int ty, u64 a, u64 b, u64 *r)
{
    u64 v;
    int w32 = ty == IT_I32;
    i64 sa = w32 ? (i64)(i32)a : (i64)a, sb = w32 ? (i64)(i32)b : (i64)b;
    u64 ua = w32 ? (u32)a : a, ub = w32 ? (u32)b : b;
    switch (op) {
    case OP_ADD: v = a + b; break;
    case OP_SUB: v = a - b; break;
    case OP_AND: v = a & b; break;
    case OP_OR: v = a | b; break;
    case OP_XOR: v = a ^ b; break;
    case OP_NOT: v = ~a; break;
    case OP_EQ: v = ua == ub; break;
    case OP_NE: v = ua != ub; break;
    case OP_SLT: v = sa < sb; break;
    case OP_SLE: v = sa <= sb; break;
    case OP_SGT: v = sa > sb; break;
    case OP_SGE: v = sa >= sb; break;
    case OP_ULT: v = ua < ub; break;
    case OP_ULE: v = ua <= ub; break;
    case OP_UGT: v = ua > ub; break;
    case OP_UGE: v = ua >= ub; break;
    case OP_ZEXT8: v = a & 0xff; break;
    case OP_ZEXT16: v = a & 0xffff; break;
    case OP_SEXT8: v = (u64)(i64)(signed char)a; break;
    case OP_SEXT16: v = (u64)(i64)(short)a; break;
    case OP_ZEXT32: v = (u32)a; break;
    case OP_SEXT32: v = (u64)(i64)(i32)a; break;
    case OP_TRUNC: v = a; break;
    default: return 0;
    }
    if (w32 || op == OP_TRUNC)
        v = (u64)(i64)(i32)v;
    *r = v;
    return 1;
}

/* A comparison of an I32 value known to lie in 0..hi (hi below 2^31: a byte loaded unsigned, a masked value)
   with the constant k, when every such value compares the same way: a predecessor that brings such a value
   decides the branch as one that brings a constant does. The case is a decoder's symbol function that
   returns a table's byte or -1 for failure, tested with "< 0" after inlining (vf_rdec_get in ufsm's volcomp:
   the symbol went through test / jl once per token). MCC_NOJTR: constants only. */
static int opt_nojtr = -1;

static int jt_range(int op, u64 hi, u64 k, u64 *r)
{
    i64 sk = (i64)(i32)(u32)k, shi = (i64)hi;
    u64 uk = (u32)k;
    int v = -1;
    switch (op) {
    case OP_SLT: v = sk <= 0 ? 0 : sk > shi ? 1 : -1; break;
    case OP_SGE: v = sk <= 0 ? 1 : sk > shi ? 0 : -1; break;
    case OP_SLE: v = sk < 0 ? 0 : sk >= shi ? 1 : -1; break;
    case OP_SGT: v = sk < 0 ? 1 : sk >= shi ? 0 : -1; break;
    case OP_ULT: v = uk == 0 ? 0 : uk > hi ? 1 : -1; break;
    case OP_UGE: v = uk == 0 ? 1 : uk > hi ? 0 : -1; break;
    case OP_ULE: v = uk >= hi ? 1 : -1; break;
    case OP_UGT: v = uk >= hi ? 0 : -1; break;
    case OP_EQ: v = uk > hi ? 0 : -1; break;
    case OP_NE: v = uk > hi ? 1 : -1; break;
    default: break;
    }
    if (v < 0)
        return 0;
    *r = (u64)v;
    return 1;
}

/* ---- who uses a value ----
   jt_used_ok and jt_rewrite asked the whole function for the uses of one value, for every block that might be
   threaded, and the dominators were computed again after each block threaded: in config2setopts of curl's
   tool_operate.c (88000 blocks, 386000 instructions with what is inlined, 31690 blocks threaded) that was six
   minutes. Now a sweep over the blocks works from one computation of the dominators and one list of uses:

   - the dominators as they were when the sweep began stay true of the blocks that are left: threading B puts
     p -> S where p -> B -> S was and takes edges away, so every path there is now was a path before (with B in
     it), and what was on all of them still is. What has become true since is not seen: a sweep may leave what the
     next one, with new dominators, takes (jump_thread sweeps until nothing changes).
   - jt_uhead[x] heads the list of x's users (jt_unext): an instruction, a phi (any of its arguments) or a block
     (its branch value). An entry is looked at again when it is read (the use may be gone), and each place that
     writes a value into an instruction or phi adds its entry (jt_use_add), so no use is missing. */
#define JT_U_INS 0
#define JT_U_PHI 1
#define JT_U_TERM 2
static u32 *jt_uhead, jt_ucap; /* per value: its first entry + 1 */
static u32 *jt_uwho, *jt_unext, jt_un, jt_uecap; /* per entry: user << 2 | kind, the next entry + 1 */
static int jt_uwant; /* the list is made when the first value is asked for (most functions have no block to thread) */

static void jt_use_add(u32 x, u32 who, u32 kind)
{
    x = ir_resolve(f, x);
    if (!jt_uhead || !x)
        return;
    if (x >= jt_ucap) {
        u32 n = x + x / 2 + 64;
        jt_uhead = (u32 *)xrealloc(jt_uhead, (size_t)n * sizeof(u32));
        memset(jt_uhead + jt_ucap, 0, (size_t)(n - jt_ucap) * sizeof(u32));
        jt_ucap = n;
    }
    if (jt_un == jt_uecap) {
        jt_uecap = jt_uecap + jt_uecap / 2 + 1024;
        jt_uwho = (u32 *)xrealloc(jt_uwho, (size_t)jt_uecap * sizeof(u32));
        jt_unext = (u32 *)xrealloc(jt_unext, (size_t)jt_uecap * sizeof(u32));
    }
    jt_uwho[jt_un] = who << 2 | kind;
    jt_unext[jt_un] = jt_uhead[x];
    jt_uhead[x] = ++jt_un;
}

static void jt_index_free(void)
{
    free(jt_uhead);
    free(jt_uwho);
    free(jt_unext);
    jt_uhead = jt_uwho = jt_unext = 0;
    jt_ucap = jt_un = jt_uecap = 0;
}

static void jt_index(void)
{
    u32 bi, v, k, n, *ops;
    jt_index_free();
    jt_ucap = f->nins + 64;
    jt_uhead = (u32 *)xmalloc((size_t)jt_ucap * sizeof(u32));
    memset(jt_uhead, 0, (size_t)jt_ucap * sizeof(u32));
    for (bi = 1; bi < f->nblk; bi++) {
        Block *ub = &f->blk[bi];
        if (ub->term == TERM_NONE)
            continue;
        for (v = ub->phis; v; v = f->ins[v].next)
            for (k = 0; k < f->ins[v].b; k++)
                jt_use_add(f->xargs[f->ins[v].a + k], v, JT_U_PHI);
        for (v = ub->first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            IR_OPS(f, i, ops, n);
            for (k = 0; k < n; k++)
                jt_use_add(ops[k], v, JT_U_INS);
            if (i->op == OP_CALL)
                jt_use_add(i->c, v, JT_U_INS);
        }
        if (ub->arg)
            jt_use_add(ub->arg, bi, JT_U_TERM);
    }
}

static int jt_used_ok_all(u32 x, u32 B, u32 S1, u32 S2, int s1d, int s2d, u32 *nin);

/* the block a use is in: a phi's argument k is used at the end of predecessor k */
static int jt_used_ok(u32 x, u32 B, u32 S1, u32 S2, int s1d, int s2d, u32 *nin)
{
    u32 e, k, n, *ops;
    if (!jt_uhead && jt_uwant)
        jt_index();
    if (!jt_uhead)
        return jt_used_ok_all(x, B, S1, S2, s1d, s2d, nin);
    for (e = x < jt_ucap ? jt_uhead[x] : 0; e; e = jt_unext[e - 1]) {
        u32 u = jt_uwho[e - 1] >> 2, kind = jt_uwho[e - 1] & 3, bi = kind == JT_U_TERM ? u : f->ins[u].blk;
        Block *ub = &f->blk[bi];
        int hit = 0;
        if (!bi || ub->term == TERM_NONE)
            continue;
        if (kind == JT_U_PHI) {
            if (f->ins[u].op != OP_PHI)
                continue;
            for (k = 0; k < f->ins[u].b; k++)
                if (ir_resolve(f, f->xargs[f->ins[u].a + k]) == x) {
                    u32 at = ub->preds[k];
                    if (at == B && (bi == S1 || bi == S2))
                        continue; /* through B's edge into a successor's phi */
                    if (rpo_num[at] == 0xffffffffU || at == B)
                        return 0;
                    if (!((s1d && dominates(S1, at)) || (s2d && dominates(S2, at))))
                        return 0;
                    ++*nin;
                }
            continue;
        }
        if (kind == JT_U_TERM) {
            hit = ub->arg && ir_resolve(f, ub->arg) == x;
        } else {
            Ins *i = &f->ins[u];
            if (i->op == OP_NOP || i->op == OP_PHI)
                continue;
            IR_OPS(f, i, ops, n);
            for (k = 0; k < n; k++)
                if (ir_resolve(f, ops[k]) == x)
                    hit = 1;
            if (i->op == OP_CALL && ir_resolve(f, i->c) == x)
                hit = 1;
        }
        if (!hit || bi == B)
            continue;
        if (rpo_num[bi] == 0xffffffffU || !((s1d && dominates(S1, bi)) || (s2d && dominates(S2, bi))))
            return 0;
        ++*nin;
    }
    return 1;
}

static int jt_used_ok_all(u32 x, u32 B, u32 S1, u32 S2, int s1d, int s2d, u32 *nin)
{
    u32 bi, v, k, n, *ops;
    for (bi = 1; bi < f->nblk; bi++) {
        Block *ub = &f->blk[bi];
        if (ub->term == TERM_NONE)
            continue;
        for (v = ub->phis; v; v = f->ins[v].next)
            for (k = 0; k < f->ins[v].b; k++)
                if (ir_resolve(f, f->xargs[f->ins[v].a + k]) == x) {
                    u32 at = ub->preds[k];
                    if (at == B && (bi == S1 || bi == S2))
                        continue; /* through B's edge into a successor's phi */
                    if (rpo_num[at] == 0xffffffffU || at == B)
                        return 0;
                    if (!((s1d && dominates(S1, at)) || (s2d && dominates(S2, at))))
                        return 0;
                    ++*nin;
                }
        for (v = ub->first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            int hit = 0;
            IR_OPS(f, i, ops, n);
            for (k = 0; k < n; k++)
                if (ir_resolve(f, ops[k]) == x)
                    hit = 1;
            if (i->op == OP_CALL && ir_resolve(f, i->c) == x)
                hit = 1;
            if (!hit)
                continue;
            if (bi == B)
                continue;
            if (rpo_num[bi] == 0xffffffffU || !((s1d && dominates(S1, bi)) || (s2d && dominates(S2, bi))))
                return 0;
            ++*nin;
        }
        if (ub->arg && ir_resolve(f, ub->arg) == x && bi != B) {
            if (rpo_num[bi] == 0xffffffffU || !((s1d && dominates(S1, bi)) || (s2d && dominates(S2, bi))))
                return 0;
            ++*nin;
        }
    }
    return 1;
}

/* replace x by r in the blocks S dominates (phi arguments: by the edge's predecessor) */
static void jt_rewrite(u32 x, u32 S, u32 r)
{
    u32 bi, v, k, n, *ops;
    if (jt_uhead) {
        u32 e;
        /* (the entries there are now: what this adds are uses of r) */
        for (e = x < jt_ucap ? jt_uhead[x] : 0; e; e = jt_unext[e - 1]) {
            u32 u = jt_uwho[e - 1] >> 2, kind = jt_uwho[e - 1] & 3;
            int hit = 0;
            bi = kind == JT_U_TERM ? u : f->ins[u].blk;
            if (!bi || f->blk[bi].term == TERM_NONE || rpo_num[bi] == 0xffffffffU)
                continue;
            if (kind == JT_U_PHI) {
                if (f->ins[u].op != OP_PHI)
                    continue;
                for (k = 0; k < f->ins[u].b; k++)
                    if (ir_resolve(f, f->xargs[f->ins[u].a + k]) == x && rpo_num[f->blk[bi].preds[k]] != 0xffffffffU &&
                        dominates(S, f->blk[bi].preds[k])) {
                        f->xargs[f->ins[u].a + k] = r;
                        hit = 1;
                    }
            } else if (!dominates(S, bi)) {
                continue;
            } else if (kind == JT_U_TERM) {
                if (f->blk[bi].arg && ir_resolve(f, f->blk[bi].arg) == x) {
                    f->blk[bi].arg = r;
                    hit = 1;
                }
            } else {
                Ins *i = &f->ins[u];
                if (i->op == OP_NOP || i->op == OP_PHI)
                    continue;
                IR_OPS(f, i, ops, n);
                for (v = 0; v < n; v++)
                    if (ir_resolve(f, ops[v]) == x) {
                        ops[v] = r;
                        hit = 1;
                    }
                if (i->op == OP_CALL && ir_resolve(f, i->c) == x) {
                    i->c = r;
                    hit = 1;
                }
            }
            if (hit)
                jt_use_add(r, u, kind);
        }
        return;
    }
    for (bi = 1; bi < f->nblk; bi++) {
        Block *ub = &f->blk[bi];
        if (ub->term == TERM_NONE || rpo_num[bi] == 0xffffffffU)
            continue;
        for (v = ub->phis; v; v = f->ins[v].next)
            for (k = 0; k < f->ins[v].b; k++)
                if (ir_resolve(f, f->xargs[f->ins[v].a + k]) == x && rpo_num[ub->preds[k]] != 0xffffffffU &&
                    dominates(S, ub->preds[k]))
                    f->xargs[f->ins[v].a + k] = r;
        if (!dominates(S, bi))
            continue;
        for (v = ub->first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            IR_OPS(f, i, ops, n);
            for (k = 0; k < n; k++)
                if (ir_resolve(f, ops[k]) == x)
                    ops[k] = r;
            if (i->op == OP_CALL && ir_resolve(f, i->c) == x)
                i->c = r;
        }
        if (ub->arg && ir_resolve(f, ub->arg) == x)
            ub->arg = r;
    }
}

#define JT_MAXP 16
#define JT_MAXI 8
/* What a branch passed on the way says of o, in predecessor p of block B: p's own branch on o (or on o == 0), when
   only one of its ways is B, or that of a block above p whose one way, to a block nothing else comes to, all of p's
   paths took. A flag set in a few ifs and tested twice (ufsm's write_spatial_ref: if (!inside) ...; if (inside)
   { ... }) is the case: the second test is decided by the first, so its block goes (and the flag, with one use left,
   becomes branches: br_bools). exact: the value is wanted, not only whether it is zero. MCC_NOJTI: off. */
static int opt_nojti = -1;
static int opt_nojtjoin = -1;

/* Device code: c (a comparison of x with a constant) known to be truth decides o, another comparison of x with a
   constant: 1 / 0, or -1. if (k < n) ... if (k + 1 < n) with n the bound min(bw, C - base) is the case (a guard
   that failed fails for every later k). The two in the same order (signed, or unsigned). MCC_NOJTCMP: off. */
static int opt_nojtcmp = -1;
static int jt_cmp_implies(u32 c, int truth, u32 o)
{
    Ins *ic = &f->ins[c], *io = &f->ins[o];
    u64 k1, k2, lo, hi, top;
    int op, op2 = io->op, uns, w64;
    if (opt_nojtcmp < 0)
        opt_nojtcmp = getenv("MCC_NOJTCMP") != 0;
    if (opt_nojtcmp || ic->op < OP_EQ || ic->op > OP_UGE || op2 < OP_EQ || op2 > OP_UGE ||
        ir_resolve(f, ic->a) != ir_resolve(f, io->a) || !ir_is_const(f, ic->b, &k1) || !ir_is_const(f, io->b, &k2))
        return -1;
    w64 = f->ins[ir_resolve(f, ic->a)].ty == IT_I64;
    if (!w64 && f->ins[ir_resolve(f, ic->a)].ty != IT_I32)
        return -1;
    op = ic->op;
    if (!truth)
        op = op == OP_EQ ? OP_NE : op == OP_NE ? OP_EQ : op == OP_SLT ? OP_SGE : op == OP_SGE ? OP_SLT : op == OP_SLE ? OP_SGT :
             op == OP_SGT ? OP_SLE : op == OP_ULT ? OP_UGE : op == OP_UGE ? OP_ULT : op == OP_ULE ? OP_UGT : OP_ULE;
    if (op == OP_NE)
        return -1; /* (a hole, not an interval) */
    uns = op >= OP_ULT || op2 >= OP_ULT;
    if ((op >= OP_SLT && op <= OP_SGE && op2 >= OP_ULT) || (op >= OP_ULT && op2 >= OP_SLT && op2 <= OP_SGE))
        return -1; /* (orders that differ) */
    if (op2 == OP_EQ || op2 == OP_NE)
        uns = op >= OP_ULT;
    /* the values in one domain: signed as i64 offset by 2^63 into u64 order, so one unsigned compare serves both */
    if (uns) {
        if (!w64) { k1 = (u32)k1; k2 = (u32)k2; }
        top = w64 ? ~(u64)0 : 0xffffffffUL;
        lo = 0;
    } else {
        if (!w64) { k1 = (u64)(i64)(i32)(u32)k1; k2 = (u64)(i64)(i32)(u32)k2; }
        k1 ^= (u64)1 << 63; k2 ^= (u64)1 << 63;
        top = w64 ? ~(u64)0 : ((u64)1 << 63) + 0x7fffffffUL;
        lo = w64 ? 0 : ((u64)1 << 63) - 0x80000000UL;
    }
    hi = top;
    switch (op) {
    case OP_EQ: lo = hi = k1; break;
    case OP_SLT: case OP_ULT: if (k1 == lo) return -1; hi = k1 - 1; break;
    case OP_SLE: case OP_ULE: hi = k1; break;
    case OP_SGT: case OP_UGT: if (k1 == top) return -1; lo = k1 + 1; break;
    default: lo = k1; break; /* (SGE, UGE) */
    }
    if (lo > hi)
        return -1;
    switch (op2) {
    case OP_EQ: return lo == hi && lo == k2 ? 1 : k2 < lo || k2 > hi ? 0 : -1;
    case OP_NE: return lo == hi && lo == k2 ? 0 : k2 < lo || k2 > hi ? 1 : -1;
    case OP_SLT: case OP_ULT: return hi < k2 ? 1 : lo >= k2 ? 0 : -1;
    case OP_SLE: case OP_ULE: return hi <= k2 ? 1 : lo > k2 ? 0 : -1;
    case OP_SGT: case OP_UGT: return lo > k2 ? 1 : hi <= k2 ? 0 : -1;
    default: return lo >= k2 ? 1 : hi < k2 ? 0 : -1; /* (SGE, UGE) */
    }
}
static int jt_implied(u32 o, u32 p, u32 B, int exact, u64 *val)
{
    u32 x = p, d, steps = 0;
    u64 z;
    int oinv = 0;
    if (opt_nojti < 0)
        opt_nojti = getenv("MCC_NOJTI") != 0;
    if (opt_nojti || (f->ins[o].ty != IT_I32 && f->ins[o].ty != IT_I64))
        return 0;
    if (exact && !ir_is_bool(f, o, 3))
        exact = 2; /* only "is zero" is a value */
    /* (x != 0 and x == 0 are what x says, the second the other way round) */
    while ((f->ins[o].op == OP_EQ || f->ins[o].op == OP_NE) && ir_is_const(f, f->ins[o].b, &z) && z == 0) {
        oinv ^= f->ins[o].op == OP_EQ;
        o = ir_resolve(f, f->ins[o].a);
    }
    for (d = p; steps < 48; steps++) {
        Block *db = &f->blk[d];
        if (db->term == TERM_BR && db->succ[0] != db->succ[1] && db->arg) {
            u32 c = ir_resolve(f, db->arg), way = 2;
            int inv = 0, hit = 0;
            if (steps == 0)
                way = db->succ[0] == B ? 0 : db->succ[1] == B ? 1 : 2;
            else if (f->blk[x].npreds == 1)
                way = db->succ[0] == x ? 0 : db->succ[1] == x ? 1 : 2;
            while ((f->ins[c].op == OP_EQ || f->ins[c].op == OP_NE) && ir_is_const(f, f->ins[c].b, &z) && z == 0) {
                inv ^= f->ins[c].op == OP_EQ;
                c = ir_resolve(f, f->ins[c].a);
            }
            hit = c == o;
            if (!hit && way < 2 && opt_dev_fn) {
                int d = jt_cmp_implies(c, ((way == 0) != inv), o);
                if (d >= 0) {
                    int nz = d != oinv;
                    if (nz && exact == 2)
                        return 0;
                    *val = nz ? 1 : 0;
                    return 1;
                }
            }
            if (hit && way < 2) {
                int nz = ((way == 0) != inv) != oinv;
                if (nz && exact == 2)
                    return 0;
                *val = nz ? 1 : 0;
                return 1;
            }
        }
        if (d == 1 || rpo_num[d] == 0xffffffffU || !idom[d] || idom[d] == d)
            return 0;
        x = d;
        d = idom[d];
    }
    return 0;
}

static u32 jt_sweep(void);

static int jump_thread(void)
{
    u32 n, nthr = 0, sweeps = 0;
    int idx;
    if (opt_nojt < 0)
        opt_nojt = getenv("MCC_NOJT") != 0;
    if (opt_nojtr < 0)
        opt_nojtr = getenv("MCC_NOJTR") != 0;
    if (opt_nojtdev < 0)
        opt_nojtdev = getenv("MCC_NOJTDEV") != 0;
    if (opt_nojt || ((opt_dev_fn || opt_cuda) && opt_nojtdev))
        return 0;
    idx = !getenv("MCC_NOJTINDEX"); /* (as it was: the function walked for every value, the dominators after every block) */
    jt_uwant = idx;
    do {
        compute_dom();
        n = jt_sweep();
        nthr += n;
        sweeps++;
    } while (n && idx);
    jt_uwant = 0;
    jt_index_free();
    if (getenv("MCC_JTLOG"))
        fprintf(stderr, "jump_thread %s: %lu blocks, %lu instructions, %lu threaded, %lu sweeps\n", f->name ? f->name : "?",
                (unsigned long)f->nblk, (unsigned long)f->nins, (unsigned long)nthr, (unsigned long)sweeps);
    return nthr != 0;
}

/* One go over the blocks; the number threaded. */
static u32 jt_sweep(void)
{
    u32 B, v, k, j, nthr = 0;
    for (B = 2; B < f->nblk; B++) {
        Block *bb = &f->blk[B];
        u32 S[2], np = bb->npreds, to[JT_MAXP], body[JT_MAXI], nb = 0, phis[JT_MAXI * 2], nphi = 0, cnt[2] = {0, 0};
        u64 val[JT_MAXI];
        u32 rrep[2][JT_MAXI * 2];
        int ok = 1, sd[2], rep[2] = {0, 0};
        if (bb->term != TERM_BR || rpo_num[B] == 0xffffffffU || np < 2 || np > JT_MAXP)
            continue;
        if (!bb->phis) {
            /* (no phi: only what a branch above says of the condition can decide) */
            u32 c0 = ir_resolve(f, bb->arg);
            if (!jt_implied(c0, bb->preds[0], B, 0, &val[0]))
                continue;
        }
        S[0] = bb->succ[0];
        S[1] = bb->succ[1];
        if (S[0] == S[1] || S[0] == B || S[1] == B || S[0] == 1 || S[1] == 1)
            continue;
        for (v = bb->first; v && ok; v = f->ins[v].next) {
            if (nb == JT_MAXI || !is_pure(f->ins[v].op) || (f->ins[v].ty != IT_I32 && f->ins[v].ty != IT_I64))
                ok = 0;
            else
                body[nb++] = v;
        }
        for (v = bb->phis; v && ok; v = f->ins[v].next)
            if (nphi == JT_MAXI * 2)
                ok = 0;
            else
                phis[nphi++] = v;
        /* the branch must depend on the phis through the body only, and each predecessor must decide it */
        for (k = 0; k < np && ok; k++) {
            u32 p = bb->preds[k], c = ir_resolve(f, bb->arg), m;
            u64 cv = 0;
            Block *pb = &f->blk[p];
            if (p == B || rpo_num[p] == 0xffffffffU || dominates(B, p) || (pb->term != TERM_JMP && pb->term != TERM_BR))
                ok = 0;
            for (j = 0; j < k && ok; j++)
                if (bb->preds[j] == p)
                    ok = 0;
            if (pb->term == TERM_BR && (pb->succ[0] == S[0] || pb->succ[0] == S[1] || pb->succ[1] == S[0] || pb->succ[1] == S[1]))
                ok = 0;
            if (!ok)
                break;
            for (m = 0; m < nb && ok; m++) {
                Ins *i = &f->ins[body[m]];
                u32 *ops, n, q;
                u64 a[3] = {0, 0, 0};
                int ar[3] = {0, 0, 0}, ety = i->ty; /* ar[q]: operand q is not a constant but an I32 in 0..a[q] */
                IR_OPS(f, i, ops, n);
                if (n > 2) {
                    ok = 0;
                    break;
                }
                /* (a comparison is of its operands' width, not its result's) */
                if (i->op >= OP_EQ && i->op <= OP_UGE)
                    ety = f->ins[ir_resolve(f, ops[0])].ty;
                for (q = 0; q < n && ok; q++) {
                    u32 o = ir_resolve(f, ops[q]), t;
                    int found = 0;
                    if (f->ins[o].op == OP_PHI && f->ins[o].blk == B)
                        o = ir_resolve(f, f->xargs[f->ins[o].a + k]);
                    for (t = 0; t < m; t++)
                        if (body[t] == o) {
                            a[q] = val[t];
                            found = 1;
                        }
                    if (!found && !ir_is_const(f, o, &a[q]) && !jt_implied(o, p, B, 1, &a[q])) {
                        if (!opt_nojtr && f->ins[o].ty == IT_I32 && ety == IT_I32 && ir_umax32(f, o) < 0x80000000UL) {
                            a[q] = ir_umax32(f, o);
                            ar[q] = 1;
                        } else {
                            ok = 0;
                        }
                    }
                }
                if (ok && (ar[0] || ar[1])) {
                    if (ar[1] || !jt_range(i->op, a[0], a[1], &val[m]))
                        ok = 0;
                } else if (ok && !jt_eval(i->op, ety, a[0], a[1], &val[m]))
                    ok = 0;
            }
            if (!ok)
                break;
            for (m = 0; m < nb; m++)
                if (body[m] == c)
                    break;
            if (m < nb) {
                cv = val[m];
            } else if (f->ins[c].op == OP_PHI && f->ins[c].blk == B) {
                if (!ir_is_const(f, ir_resolve(f, f->xargs[f->ins[c].a + k]), &cv))
                    ok = 0;
            } else if (!jt_implied(c, p, B, 0, &cv)) {
                ok = 0;
            }
            to[k] = cv ? 0 : 1;
            cnt[to[k]]++;
        }
        if (!ok)
            continue;
        sd[0] = f->blk[S[0]].npreds == 1;
        sd[1] = f->blk[S[1]].npreds == 1;
        /* A successor with other predecessors (the join of an if: if (j < q) {...} if (j + 1 < q) {...}, the second
           test decided by the first) can take B's phis too when each of its other predecessors is reached only through
           the other successor, which has B alone before it: a new phi there gets, per predecessor, the value B's phi had
           on that way (bwd_data_s2_mx2_k's 32 x 8 guarded loads: the guard after a taken one stayed, tested again).
           MCC_NOJTJOIN: off. */
        if (opt_nojtjoin < 0)
            opt_nojtjoin = getenv("MCC_NOJTJOIN") != 0;
        for (j = 0; j < 2 && !opt_nojtjoin && opt_dev_fn; j++) {
            Block *sb = &f->blk[S[j]];
            u32 q;
            if (sd[j] || !sd[1 - j] || !cnt[j] || !cnt[1 - j] || sb->npreds > JT_MAXP)
                continue;
            rep[j] = 1;
            for (q = 0; q < sb->npreds; q++) {
                u32 p = sb->preds[q];
                if (p != B && (rpo_num[p] == 0xffffffffU || !dominates(S[1 - j], p)))
                    rep[j] = 0;
            }
        }
        for (j = 0; j < 2 && ok; j++) {
            u32 nq = 0;
            for (v = f->blk[S[j]].phis; v; v = f->ins[v].next)
                nq++;
            if (nq > 64)
                ok = 0;
        }
        /* the body's values: only in B */
        for (k = 0; k < nb && ok; k++) {
            u32 nin = 0;
            ok = jt_used_ok(body[k], B, S[0], S[1], 0, 0, &nin);
        }
        for (k = 0; k < nb && ok; k++) {
            /* (nor in the successors' phis) */
            for (j = 0; j < 2 && ok; j++)
                for (v = f->blk[S[j]].phis; v; v = f->ins[v].next) {
                    u32 bi2 = pred_index(S[j], B);
                    if (bi2 != 0xffffffffU && ir_resolve(f, f->xargs[f->ins[v].a + bi2]) == body[k])
                        ok = 0;
                }
        }
        for (k = 0; k < nphi && ok; k++) {
            u32 nin = 0;
            ok = jt_used_ok(phis[k], B, S[0], S[1], sd[0] || rep[0], sd[1] || rep[1], &nin);
        }
        if (!ok)
            continue;
        /* each successor: the predecessors that now come to it, its phis' arguments for them, and B's phis in what it
           dominates */
        for (j = 0; j < 2; j++) {
            u32 s = S[j], bi = pred_index(s, B), first = 1, old[64], orig[64], nold = 0, q;
            if (!cnt[j])
                continue;
            for (q = f->blk[s].phis; q && nold < 64; q = f->ins[q].next) {
                orig[nold] = ir_resolve(f, f->xargs[f->ins[q].a + bi]); /* (B's edge, before it is rewritten) */
                old[nold++] = q;
            }
            if (sd[j]) {
                for (k = 0; k < nphi; k++) {
                    u32 x = phis[k], r = 0;
                    if (cnt[j] == 1) {
                        for (v = 0; v < np; v++)
                            if (to[v] == j)
                                r = ir_resolve(f, f->xargs[f->ins[x].a + v]);
                    } else {
                        r = ir_raw(f, OP_PHI, f->ins[x].ty, 0, 0);
                        for (v = 0; v < np; v++)
                            if (to[v] == j) {
                                ir_phi_add_arg(f, r, ir_resolve(f, f->xargs[f->ins[x].a + v]));
                                jt_use_add(f->xargs[f->ins[x].a + v], r, JT_U_PHI);
                            }
                        f->ins[r].blk = s;
                        f->ins[r].next = f->blk[s].phis;
                        f->blk[s].phis = r;
                    }
                    rrep[j][k] = r;
                    jt_rewrite(x, s, r);
                }
            }
            /* the successor's own phis: B's edge becomes one per predecessor that comes */
            for (v = 0; v < np; v++) {
                u32 p = bb->preds[v], t;
                if (to[v] != j)
                    continue;
                if (first) {
                    f->blk[s].preds[bi] = p;
                    for (t = 0; t < nold; t++) {
                        u32 a = orig[t];
                        if (f->ins[a].op == OP_PHI && f->ins[a].blk == B)
                            a = ir_resolve(f, f->xargs[f->ins[a].a + v]);
                        f->xargs[f->ins[old[t]].a + bi] = a;
                        jt_use_add(a, old[t], JT_U_PHI);
                    }
                    first = 0;
                } else {
                    ir_add_pred(f, s, p);
                    for (t = 0; t < nold; t++) {
                        u32 a = orig[t];
                        if (f->ins[a].op == OP_PHI && f->ins[a].blk == B)
                            a = ir_resolve(f, f->xargs[f->ins[a].a + v]);
                        ir_phi_add_arg(f, old[t], a);
                        jt_use_add(a, old[t], JT_U_PHI);
                    }
                }
                for (q = 0; q < 2; q++)
                    if (f->blk[p].succ[q] == B && (q == 0 || f->blk[p].term == TERM_BR))
                        f->blk[p].succ[q] = s;
            }
        }
        /* (the join: its predecessors as they now are, B's ones and those of the other successor's side) */
        for (j = 0; j < 2; j++) {
            u32 s = S[j], q, t;
            if (!rep[j])
                continue;
            for (k = 0; k < nphi; k++) {
                u32 x = phis[k], r = ir_raw(f, OP_PHI, f->ins[x].ty, 0, 0), av[2 * JT_MAXP];
                for (q = 0; q < f->blk[s].npreds && q < 2 * JT_MAXP; q++) {
                    u32 p = f->blk[s].preds[q], a = rrep[1 - j][k];
                    for (t = 0; t < np; t++)
                        if (bb->preds[t] == p && to[t] == j)
                            a = ir_resolve(f, f->xargs[f->ins[x].a + t]);
                    av[q] = a;
                }
                ir_phi_set_args(f, r, av, q);
                for (t = 0; t < q; t++)
                    jt_use_add(av[t], r, JT_U_PHI);
                f->ins[r].blk = s;
                f->ins[r].next = f->blk[s].phis;
                f->blk[s].phis = r;
                jt_rewrite(x, s, r);
            }
        }
        for (j = 0; j < 2; j++)
            if (!cnt[j])
                remove_edge(B, S[j]);
        /* B is gone */
        bb = &f->blk[B];
        for (v = bb->phis; v; v = f->ins[v].next)
            f->ins[v].op = OP_NOP;
        for (v = bb->first; v; v = f->ins[v].next) {
            f->ins[v].op = OP_NOP;
            f->ins[v].blk = 0;
        }
        bb->phis = bb->first = bb->last = 0;
        bb->term = TERM_NONE;
        bb->arg = 0;
        bb->npreds = 0;
        nthr++;
        if (!jt_uwant)
            compute_dom();
    }
    return nthr;
}

/* Device code: one predecessor p of B that decides B's branch (jt_implied) goes straight to the successor Sd it
   decides, B staying for the others. The other successor So has B alone before it, so what B's phis give on the
   way through So stays as it is; Sd gets a phi per phi of B (p's argument, or the phi itself on the old edges),
   which takes its place in what Sd dominates. B's other instructions are used in B only. The chain
   if (k < n) {...} if (k + 1 < n) {...} ... (bwd_data_s2_mx2_k's channel guard, k < min(bw, C - base) over 32
   unrolled k) is the case: a guard that failed went through every later test and its phi copies; now it goes
   to the end. MCC_NOJTP: off. */
static int opt_nojtp = -1;
#define JTP_MAXPHI 192 /* (an unrolled step carries 32 sums and 32 loaded values, and what the guards before it merged) */
#define JTP_MAXH 64 /* (fwd_epilogue's join: some 40 index values ahead of the flag test) */

static int jtp_use_ok(u32 x, u32 B, u32 Sd, u32 So, int body)
{
    u32 bi, v, k, n, *ops;
    for (bi = 1; bi < f->nblk; bi++) {
        Block *ub = &f->blk[bi];
        if (ub->term == TERM_NONE || rpo_num[bi] == 0xffffffffU)
            continue;
        for (v = ub->phis; v; v = f->ins[v].next)
            for (k = 0; k < f->ins[v].b; k++)
                if (ir_resolve(f, f->xargs[f->ins[v].a + k]) == x) {
                    u32 at = ub->preds[k];
                    if (rpo_num[at] == 0xffffffffU)
                        return 0;
                    if (at == B ? bi != So && (body || bi != Sd) : !dominates(So, at) && (body || !dominates(Sd, at)))
                        return 0;
                }
        for (v = ub->first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            int hit = 0;
            IR_OPS(f, i, ops, n);
            for (k = 0; k < n; k++)
                if (ir_resolve(f, ops[k]) == x)
                    hit = 1;
            if (i->op == OP_CALL && ir_resolve(f, i->c) == x)
                hit = 1;
            if (hit && bi != B && !dominates(So, bi) && (body || !dominates(Sd, bi)))
                return 0;
        }
        if (ub->arg && ir_resolve(f, ub->arg) == x && bi != B && !dominates(So, bi) && (body || !dominates(Sd, bi)))
            return 0;
    }
    return 1;
}

/* c, B's condition, on the way in from predecessor k: decided when it is a phi of B, or a comparison of phis of B
   and constants, whose arguments on that way are constants (a flag set on some ways: fwd_epilogue's mx_done, set by
   the epilogue variant that ran and tested by the next, behind the index arithmetic the passes put in the join) */
static int jtp_phi_decides(u32 c, u32 B, u32 k, u64 *cv)
{
    Ins *i = &f->ins[c];
    u64 a[2];
    u32 q;
    if (i->op == OP_PHI && i->blk == B)
        return ir_is_const(f, ir_resolve(f, f->xargs[i->a + k]), cv);
    if (i->op < OP_EQ || i->op > OP_UGE)
        return 0;
    for (q = 0; q < 2; q++) {
        u32 o = ir_resolve(f, q ? i->b : i->a);
        if (f->ins[o].op == OP_PHI && f->ins[o].blk == B)
            o = ir_resolve(f, f->xargs[f->ins[o].a + k]);
        if (!ir_is_const(f, o, &a[q]))
            return 0;
    }
    return jt_eval(i->op, f->ins[ir_resolve(f, i->a)].ty, a[0], a[1], cv);
}

static int jt_partial(void)
{
    u32 B, v, k, q;
    int changed = 0;
    if (opt_nojtp < 0)
        opt_nojtp = getenv("MCC_NOJTP") != 0;
    if (opt_nojtp || !opt_dev_fn || opt_nojt > 0 || opt_nojtdev > 0)
        return 0;
    compute_dom();
    for (B = 2; B < f->nblk; B++) {
        Block *bb = &f->blk[B];
        u32 c, p = 0, pk = 0, d = 2, Sd, So, nphi = 0, hs[JTP_MAXH], nh = 0;
        u64 cv;
        int ok = 1, mk = 1;
        if (bb->term != TERM_BR || rpo_num[B] == 0xffffffffU || bb->npreds < 2 || bb->npreds > JT_MAXP || !bb->arg ||
            bb->succ[0] == bb->succ[1] || bb->succ[0] == B || bb->succ[1] == B || bb->succ[0] == 1 || bb->succ[1] == 1)
            continue;
        c = ir_resolve(f, bb->arg);
        /* (not a loop's head: a way round it into the loop's body would make a loop with two ways in) */
        for (k = 0; k < bb->npreds; k++)
            if (rpo_num[bb->preds[k]] != 0xffffffffU && dominates(B, bb->preds[k]))
                break;
        if (k < bb->npreds)
            continue;
        for (k = 0; k < bb->npreds && d == 2; k++) {
            u32 pp = bb->preds[k];
            Block *pb = &f->blk[pp];
            if (pp == B || rpo_num[pp] == 0xffffffffU || dominates(B, pp) || (pb->term != TERM_JMP && pb->term != TERM_BR))
                continue;
            if (pb->term == TERM_BR && pb->succ[0] == pb->succ[1])
                continue;
            for (q = 0; q < bb->npreds; q++)
                if (q != k && bb->preds[q] == pp)
                    break;
            if (q < bb->npreds)
                continue;
            if (!jtp_phi_decides(c, B, k, &cv) && !jt_implied(c, pp, B, 0, &cv))
                continue;
            p = pp;
            pk = k;
            d = cv ? 0 : 1;
        }
        if (d == 2)
            continue;
        /* (not the join of a || b or a && b whose second test is a few instructions: p's branch around a block
           that only makes b. That becomes one test of both, a | b, as NVIDIA's compiler writes it; threaded, it
           stayed a branch a test: a 5-point stencil's border test, four of them, 23.4 -> 22.3 us on an RTX PRO
           4000. MCC_NOJTPOR: threaded all the same.) */
        if (bb->npreds == 2 && bb->phis && !f->ins[bb->phis].next && !getenv("MCC_NOJTPOR")) {
            u32 m = bb->preds[1 - pk];
            Block *mb = &f->blk[m];
            if (mb->term == TERM_JMP && mb->npreds == 1 && mb->preds[0] == p && !mb->phis && chain_block(m))
                continue;
        }
        /* (nor a branch of B that only chooses a value for a phi - both ways empty to one join, or one way empty
           to the other: a select, after if-conversion. A clamp "x < 0 ? 0 : x <= K ? x : K" with K a constant is such
           a chain: on the way that chose 0, "0 <= K" is decided, and threaded it stayed three branches, the add of x
           made again on each way; with K a kernel's parameter it was min and selp. nwc's strided convs with their
           sizes written in: 16-29% slower than with the sizes passed (k74 3.44 -> 4.43 ms). MCC_NOJTPSEL: threaded
           all the same.) */
        if (!getenv("MCC_NOJTPSEL")) {
            u32 s0 = bb->succ[0], s1 = bb->succ[1];
            Block *b0 = &f->blk[s0], *b1 = &f->blk[s1];
            int e0 = b0->term == TERM_JMP && !b0->first && !b0->phis && b0->npreds == 1 && s0 != B;
            int e1 = b1->term == TERM_JMP && !b1->first && !b1->phis && b1->npreds == 1 && s1 != B;
            u32 jn = e0 && e1 && b0->succ[0] == b1->succ[0] ? b0->succ[0] : e0 && b0->succ[0] == s1 ? s1 : e1 && b1->succ[0] == s0 ? s0 : 0;
            if (jn && jn != B && jn != 1 && f->blk[jn].phis)
                continue;
        }
        Sd = bb->succ[d];
        So = bb->succ[1 - d];
        /* (nor a guard around a load and little else, "x[c] = c < C ? in[c] : 0" over unrolled c: left alone, the GPU's
           assembler makes every such load a predicated one and has them all in flight together; threaded, each
           guard's way out stood between one load and the next, and the kernel waited for memory once per load. ufsm's
           conv1_to_mx_t_k, seven inputs: 1.18 -> 0.97 ms, nvcc 0.96. MCC_NOJTPLD: threaded all the same.) */
        if (f->blk[So].npreds == 1 && f->blk[So].term == TERM_JMP && f->blk[So].succ[0] == Sd && !f->blk[So].phis && !getenv("MCC_NOJTPLD")) {
            u32 nl = 0, ni = 0;
            for (v = f->blk[So].first; v; v = f->ins[v].next) {
                int op = f->ins[v].op;
                if (op == OP_LOAD)
                    nl++;
                else if (!is_pure(op) && !(op == OP_CALL && ptx_pure_call(f, v))) /* (a half's conversion is a call) */
                    break;
                ni++;
            }
            if (!v && nl && ni <= 12)
                continue;
        }
        if (f->blk[So].npreds != 1 || f->blk[Sd].npreds >= JT_MAXP || Sd == p ||
            (f->blk[p].term == TERM_BR && (f->blk[p].succ[0] == Sd || f->blk[p].succ[1] == Sd)))
            continue;
        /* (B above all of Sd's ways: B's phis may be used below Sd, and get one there; else they are not, B being
           above none of Sd's blocks) */
        for (k = 0; k < f->blk[Sd].npreds; k++)
            if (f->blk[Sd].preds[k] != B && (rpo_num[f->blk[Sd].preds[k]] == 0xffffffffU || !dominates(B, f->blk[Sd].preds[k])))
                mk = 0;
        /* B's instructions: used on So's side only, or (wanted below Sd too: values the program's index arithmetic
           shares between the unrolled steps) made of values from above B, and then moved up to B's dominator, where
           p's way has them as well. No division: it is done where it was. */
        nh = 0;
        for (v = bb->first; v && ok; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            u32 *ops, n, q2, t;
            if (!is_pure(i->op))
                ok = 0;
            else if (!jtp_use_ok(v, B, Sd, So, 1)) {
                ok = nh < JTP_MAXH && i->op != OP_SDIV && i->op != OP_UDIV && i->op != OP_SREM && i->op != OP_UREM &&
                     i->op != OP_PHI && idom[B] && idom[B] != B;
                IR_OPS(f, i, ops, n);
                for (q2 = 0; q2 < n && ok; q2++) {
                    u32 o = ir_resolve(f, ops[q2]);
                    if (f->ins[o].blk == B) {
                        for (t = 0; t < nh && hs[t] != o; t++)
                            ;
                        ok = t < nh;
                    }
                }
                if (ok)
                    hs[nh++] = v;
            }
        }
        for (v = bb->phis; v && ok; v = f->ins[v].next, nphi++)
            ok = nphi < JTP_MAXPHI && jtp_use_ok(v, B, Sd, So, 0);
        /* (Sd's phis: what B's edge brings, for p) */
        for (v = f->blk[Sd].phis; v && ok; v = f->ins[v].next) {
            u32 a = ir_resolve(f, f->xargs[f->ins[v].a + pred_index(Sd, B)]), t;
            for (t = 0; t < nh && hs[t] != a; t++)
                ;
            if (f->ins[a].blk == B && f->ins[a].op != OP_PHI && t == nh)
                ok = 0;
        }
        if (!ok)
            continue;
        for (k = 0; k < nh; k++) {
            ir_remove(f, hs[k]);
            ir_append(f, idom[B], hs[k]);
        }
        {
            u32 bi = pred_index(Sd, B), nps, old[JTP_MAXPHI], nold = 0, newp[JTP_MAXPHI];
            for (v = f->blk[Sd].phis; v && nold < JTP_MAXPHI; v = f->ins[v].next)
                old[nold++] = v;
            if (v)
                continue;
            /* B's phis: one in Sd each */
            nps = f->blk[Sd].npreds;
            k = 0;
            for (v = mk ? bb->phis : 0; v; v = f->ins[v].next) {
                u32 r = ir_raw(f, OP_PHI, f->ins[v].ty, 0, 0), av[JT_MAXP + 1];
                for (q = 0; q < nps; q++)
                    av[q] = v;
                av[nps] = ir_resolve(f, f->xargs[f->ins[v].a + pk]);
                ir_phi_set_args(f, r, av, nps + 1);
                f->ins[r].blk = Sd;
                newp[k++] = r;
            }
            /* Sd's own phis: p's argument is what B's edge brought, seen from p */
            for (q = 0; q < nold; q++) {
                u32 a = ir_resolve(f, f->xargs[f->ins[old[q]].a + bi]);
                if (f->ins[a].op == OP_PHI && f->ins[a].blk == B)
                    a = ir_resolve(f, f->xargs[f->ins[a].a + pk]);
                ir_phi_add_arg(f, old[q], a);
            }
            ir_add_pred(f, Sd, p);
            k = 0;
            for (v = mk ? bb->phis : 0; v; v = f->ins[v].next) {
                jt_rewrite(v, Sd, newp[k]);
                /* (jt_rewrite took the new phi's own arguments on Sd's old edges for uses: they are B's phi) */
                for (q = 0; q < nps; q++)
                    f->xargs[f->ins[newp[k]].a + q] = v;
                f->ins[newp[k]].next = f->blk[Sd].phis;
                f->blk[Sd].phis = newp[k];
                k++;
            }
            for (q = 0; q < 2; q++)
                if (f->blk[p].succ[q] == B && (q == 0 || f->blk[p].term == TERM_BR))
                    f->blk[p].succ[q] = Sd;
            remove_edge(p, B);
            changed = 1;
            compute_dom();
        }
    }
    return changed;
}

/* How many times each value is used, as things stand now. */
static u32 *count_uses(u32 *nuses)
{
    u32 *uses = (u32 *)xmalloc(f->nins * sizeof(u32)), bi, n, j, v, *ops;
    *nuses = f->nins;
    memset(uses, 0, f->nins * sizeof(u32));
    for (bi = 1; bi < f->nblk; bi++) {
        Block *ub = &f->blk[bi];
        if (ub->term == TERM_NONE)
            continue;
        for (v = ub->phis; v; v = f->ins[v].next)
            for (j = 0; j < f->ins[v].b; j++)
                uses[ir_resolve(f, f->xargs[f->ins[v].a + j])]++;
        for (v = ub->first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            IR_OPS(f, i, ops, n);
            for (j = 0; j < n; j++)
                uses[f->ins[ops[j]].op == OP_COPY ? ir_resolve(f, ops[j]) : ops[j]]++;
            if (i->op == OP_CALL)
                uses[ir_resolve(f, i->c)]++;
        }
        if (ub->arg)
            uses[ir_resolve(f, ub->arg)]++;
    }
    return uses;
}

/* Is block u reached only through s (a chain of blocks with one predecessor each, up to s)? */
static int only_through(u32 u, u32 s)
{
    int n;
    for (n = 0; n < 16; n++) {
        if (u == s)
            return 1;
        if (f->blk[u].npreds != 1)
            return 0;
        u = f->blk[u].preds[0];
    }
    return 0;
}

/* The uses of x but skip: bit s set when all are beyond successor s of b (reached only through it, and it only
   from b). */
static int uses_beyond(u32 b, u32 x, u32 skip)
{
    Block *bb = &f->blk[b];
    u32 c, v, k, n, *ops, s[2];
    int good[2], side;
    if (f->nins > 200000)
        return 0;
    s[0] = bb->succ[0];
    s[1] = bb->succ[1];
    for (side = 0; side < 2; side++)
        good[side] = s[side] != b && s[0] != s[1] && f->blk[s[side]].npreds == 1;
    /* (one walk for both sides: each reader of x strikes the sides it is not beyond) */
#define UB_USE(blk) \
    for (side = 0; side < 2; side++) \
        if (good[side] && !only_through(blk, s[side])) \
            good[side] = 0;
    for (c = 1; c < f->nblk && (good[0] || good[1]); c++) {
        Block *cb = &f->blk[c];
        if (cb->term == TERM_NONE)
            continue;
        for (v = cb->phis; v; v = f->ins[v].next)
            for (k = 0; k < f->ins[v].b; k++)
                if (ir_resolve(f, f->xargs[f->ins[v].a + k]) == x) {
                    if (v == x)
                        good[0] = good[1] = 0;
                    else
                        UB_USE(cb->preds[k])
                }
        for (v = cb->first; v; v = f->ins[v].next) {
            int r = 0;
            if (v == skip)
                continue;
            IR_OPS(f, &f->ins[v], ops, n);
            for (k = 0; k < n; k++)
                r |= ir_resolve(f, ops[k]) == x;
            if (f->ins[v].op == OP_CALL)
                r |= ir_resolve(f, f->ins[v].c) == x;
            if (r)
                UB_USE(c)
        }
        if (cb->arg && ir_resolve(f, cb->arg) == x)
            UB_USE(c)
    }
#undef UB_USE
    return good[0] | good[1] << 1;
}

/* The phis of block b other than p: bit s set when all their uses are beyond successor s of b (reached only through
   it, and it only from b), so that a predecessor sent past b to the other successor needs none of them. */
static int phis_under(u32 b, u32 p)
{
    Block *bb = &f->blk[b];
    u32 c, v, k, n, *ops, s[2];
    int res = 0, side;
    if (f->nins > 200000)
        return 0;
    s[0] = bb->succ[0];
    s[1] = bb->succ[1];
    for (side = 0; side < 2; side++) {
        int good = s[side] != b && s[0] != s[1] && f->blk[s[side]].npreds == 1;
        for (c = 1; c < f->nblk && good; c++) {
            Block *cb = &f->blk[c];
            if (cb->term == TERM_NONE)
                continue;
            for (v = cb->phis; v && good; v = f->ins[v].next)
                for (k = 0; k < f->ins[v].b && good; k++) {
                    u32 x = ir_resolve(f, f->xargs[f->ins[v].a + k]);
                    if (x != p && f->ins[x].op == OP_PHI && f->ins[x].blk == b && (x == v || !only_through(cb->preds[k], s[side])))
                        good = 0;
                }
            for (v = cb->first; v && good; v = f->ins[v].next) {
                IR_OPS(f, &f->ins[v], ops, n);
                for (k = 0; k < n && good; k++) {
                    u32 x = ir_resolve(f, ops[k]);
                    if (x != p && f->ins[x].op == OP_PHI && f->ins[x].blk == b && !only_through(c, s[side]))
                        good = 0;
                }
                if (f->ins[v].op == OP_CALL) {
                    u32 x = ir_resolve(f, f->ins[v].c);
                    if (x != p && f->ins[x].op == OP_PHI && f->ins[x].blk == b && !only_through(c, s[side]))
                        good = 0;
                }
            }
            if (good && cb->arg) {
                u32 x = ir_resolve(f, cb->arg);
                if (x != p && f->ins[x].op == OP_PHI && f->ins[x].blk == b && !only_through(c, s[side]))
                    good = 0;
            }
        }
        if (good)
            res |= 1 << side;
    }
    return res;
}

/* x86-64 host, -O2: a call of the function to itself whose result is returned, or added to something and the sum
   returned, with nothing done after it but arithmetic, becomes a jump back to the start: the parameters take the
   call's arguments, and what would have been added is added to a running sum that every other return adds to its
   value (clang's tail recursion elimination with an accumulator). fib (n - 1) + fib (n - 2): the second call is a
   loop. Integer addition only, mod 2^n, so the order of the sums does not matter. Not in a function with stack
   slots in use, alloca, variadic arguments or a returned record. MCC_NOTRE: off. */
#define TRE_MAX 8
static int tail_recursion(void)
{
    static int off = -1;
    u32 site[TRE_MAX], scall[TRE_MAX], sadd[TRE_MAX], sret[TRE_MAX], nsite = 0;
    u32 *uses, nuses, b, v, k, j, H, acc = 0, *pphi, *ophi, *args, nfirst;
    int ty = f->ret_ty, isint = ty == IT_I32 || ty == IT_I64;
    if (off < 0)
        off = getenv("MCC_NOTRE") != 0;
    if (off || f->variadic || f->has_sret || (!isint && ty != IT_VOID) || f->nparams > 16)
        return 0;
    for (b = 1; b < f->nblk; b++) {
        if (f->blk[b].term == TERM_NONE)
            continue;
        for (v = f->blk[b].first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            u32 *ops, n;
            if (i->op == OP_VASTART || i->op == OP_FRAMEADDR || (i->op == OP_CALL && (i->flags & (IF_ALLOCA | IF_ASM))))
                return 0;
            IR_OPS(f, i, ops, n);
            for (j = 0; j < n; j++)
                if (f->ins[ir_resolve(f, ops[j])].op == OP_SLOT)
                    return 0;
        }
    }
    uses = count_uses(&nuses);
    for (b = 1; b < f->nblk && nsite < TRE_MAX; b++) {
        Block *bb = &f->blk[b];
        u32 r, c, R = 0, x;
        Ins *ci;
        if (bb->term == TERM_RET) {
            r = bb->arg ? ir_resolve(f, bb->arg) : 0;
        } else if (bb->term == TERM_JMP && f->blk[bb->succ[0]].term == TERM_RET && !f->blk[bb->succ[0]].first && bb->succ[0] != b) {
            /* to a block that only returns (the value a phi of it) */
            Block *rb = &f->blk[bb->succ[0]];
            R = bb->succ[0];
            if (isint) {
                u32 ph = rb->arg ? ir_resolve(f, rb->arg) : 0;
                if (!ph || f->ins[ph].op != OP_PHI || f->ins[ph].blk != R || rb->phis != ph || f->ins[ph].next || uses[ph] != 1)
                    continue;
                r = ir_resolve(f, f->xargs[f->ins[ph].a + pred_index(R, b)]);
            } else {
                if (rb->phis)
                    continue;
                r = 0;
            }
        } else {
            continue;
        }
        /* the call: the last thing in the block but arithmetic */
        for (c = bb->last; c && f->ins[c].op != OP_CALL; c = f->ins[c].prev)
            if (!is_pure(f->ins[c].op) || f->ins[c].op == OP_ASMOUT)
                break;
        if (!c || f->ins[c].op != OP_CALL)
            continue;
        ci = &f->ins[c];
        x = ir_resolve(f, ci->c);
        if (ci->flags || f->ins[x].op != OP_ADDR || f->ins[x].a != f->sym || f->ins[x].b || ci->b != f->nparams ||
            ci->ty != ty || (f->xargs[ci->a - 1] != f->nparams && f->xargs[ci->a - 1] != 0xffffffffU))
            continue;
        if (isint) {
            Ins *ri = &f->ins[r];
            if (r != c) {
                u32 a;
                if (!r || ri->op != OP_ADD || ri->ty != ty || ri->blk != b || uses[c] != 1 || uses[r] != 1)
                    continue;
                a = ir_resolve(f, ri->a) == c ? ir_resolve(f, ri->b) : ir_resolve(f, ri->b) == c ? ir_resolve(f, ri->a) : 0;
                if (!a || a == c)
                    continue;
                if (f->ins[a].blk == b) { /* made before the call (so not from its result) */
                    for (v = f->ins[c].next; v && v != a; v = f->ins[v].next)
                        ;
                    if (v)
                        continue;
                }
                sadd[nsite] = a;
            } else {
                if (uses[c] != 1)
                    continue;
                sadd[nsite] = 0;
            }
        } else {
            if (uses[c])
                continue;
            sadd[nsite] = 0;
        }
        site[nsite] = b;
        scall[nsite] = c;
        sret[nsite] = R;
        nsite++;
    }
    free(uses);
    if (!nsite)
        return 0;
    /* the start moves to a block of its own, H, which the sites jump back to */
    H = ir_new_block(f);
    f->blk[H].term = f->blk[1].term;
    f->blk[H].arg = f->blk[1].arg;
    f->blk[H].succ[0] = f->blk[1].succ[0];
    f->blk[H].succ[1] = f->blk[1].succ[1];
    for (k = 0; k < 2; k++) {
        u32 sb = f->blk[H].succ[k];
        if ((f->blk[H].term == TERM_BR || (k == 0 && f->blk[H].term == TERM_JMP)) && sb)
            for (j = 0; j < f->blk[sb].npreds; j++)
                if (f->blk[sb].preds[j] == 1)
                    f->blk[sb].preds[j] = H;
        if (f->blk[H].term == TERM_BR && f->blk[H].succ[0] == f->blk[H].succ[1])
            break; /* (both ways to one block: its one entry was renamed) */
    }
    for (v = f->blk[1].first; v; v = nfirst) {
        nfirst = f->ins[v].next;
        if (f->ins[v].op == OP_PARAM)
            continue;
        ir_remove(f, v);
        ir_append(f, H, v);
    }
    f->blk[1].term = TERM_JMP;
    f->blk[1].arg = 0;
    f->blk[1].succ[0] = H;
    f->blk[1].succ[1] = 0;
    ir_add_pred(f, H, 1);
    for (k = 0; k < nsite; k++) {
        if (site[k] == 1)
            site[k] = H; /* (its instructions are H's now) */
        ir_add_pred(f, H, site[k]);
    }
    /* the parameters' phis */
    pphi = (u32 *)xmalloc((f->nparams + 1) * sizeof(u32));
    args = (u32 *)xmalloc((nsite + 1) * sizeof(u32));
    memset(pphi, 0, (f->nparams + 1) * sizeof(u32));
    for (v = f->blk[1].first; v; v = f->ins[v].next)
        if (f->ins[v].op == OP_PARAM && f->ins[v].a < f->nparams)
            pphi[f->ins[v].a] = v;
    ophi = (u32 *)xmalloc((f->nparams + 1) * sizeof(u32));
    for (k = 0; k < f->nparams; k++) {
        u32 p = pphi[k], ph;
        ophi[k] = 0;
        if (!p)
            continue;
        ph = ir_phi(f, H, f->ins[p].ty);
        args[0] = p;
        for (j = 0; j < nsite; j++)
            args[j + 1] = ir_resolve(f, f->xargs[f->ins[scall[j]].a + k]);
        ir_phi_set_args(f, ph, args, nsite + 1);
        ophi[k] = ph;
    }
    /* every use of a parameter but the way in takes its phi (the calls' arguments and the sums' terms too) */
    for (k = 0; k < f->nparams; k++) {
        u32 p = pphi[k], ph = ophi[k];
        if (!p)
            continue;
        for (b = 1; b < f->nblk; b++) {
            if (f->blk[b].term == TERM_NONE)
                continue;
            for (v = f->blk[b].phis; v; v = f->ins[v].next)
                for (j = b == H ? 1 : 0; j < f->ins[v].b; j++)
                    if (ir_resolve(f, f->xargs[f->ins[v].a + j]) == p)
                        f->xargs[f->ins[v].a + j] = ph;
            for (v = f->blk[b].first; v; v = f->ins[v].next) {
                Ins *i = &f->ins[v];
                u32 *ops, n;
                if (i->op == OP_PARAM)
                    continue;
                IR_OPS(f, i, ops, n);
                for (j = 0; j < n; j++)
                    if (ir_resolve(f, ops[j]) == p)
                        ops[j] = ph;
            }
            if (f->blk[b].arg && ir_resolve(f, f->blk[b].arg) == p)
                f->blk[b].arg = ph;
        }
        for (j = 0; j < nsite; j++)
            if (sadd[j] == p)
                sadd[j] = ph;
    }
    free(ophi);
    if (isint) {
        acc = ir_phi(f, H, ty);
        args[0] = ir_const(f, ty, 0);
        for (j = 0; j < nsite; j++) {
            u32 a = sadd[j];
            if (a) {
                a = ir_raw(f, OP_ADD, ty, acc, a);
                ir_append(f, site[j], a);
            } else {
                a = acc;
            }
            args[j + 1] = a;
        }
        ir_phi_set_args(f, acc, args, nsite + 1);
    }
    /* the sites jump back; the call and its sum go */
    for (k = 0; k < nsite; k++) {
        u32 sb = site[k], c = scall[k];
        if (sret[k])
            remove_pred(sret[k], pred_index(sret[k], sb));
        if (isint) {
            u32 r = c;
            for (v = f->ins[c].next; v; v = f->ins[v].next)
                if (f->ins[v].op == OP_ADD && (ir_resolve(f, f->ins[v].a) == c || ir_resolve(f, f->ins[v].b) == c))
                    r = v;
            if (r != c)
                ir_remove(f, r);
        }
        ir_remove(f, c);
        f->blk[sb].term = TERM_JMP;
        f->blk[sb].arg = 0;
        f->blk[sb].succ[0] = H;
        f->blk[sb].succ[1] = 0;
    }
    /* every other return adds the sum */
    for (b = 1; isint && b < f->nblk; b++) {
        u32 t;
        if (f->blk[b].term != TERM_RET || !f->blk[b].arg || (b != H && !f->blk[b].npreds))
            continue;
        t = ir_raw(f, OP_ADD, ty, acc, f->blk[b].arg);
        ir_append(f, b, t);
        f->blk[b].arg = t;
    }
    free(pphi);
    free(args);
    f->copies = 1;
    compute_dom(); /* (simplify_cfg starts from the dominators as they are: H dominates the old start's ways now) */
    if (getenv("MCC_TRELOG"))
        fprintf(stderr, "tre: %s, %u calls\n", f->name ? f->name : "?", nsite);
    return 1;
}

/* *p = a; ...; if (c) { cheap; *p = b; }: *p = c ? b : a, the arm's cheap values worked out before the test (clang:
   speculating a store into a select). B stores to p, then does nothing to memory up to its branch; one way is a
   block that only B enters, works out at most four pure values and stores to the same p, and goes on where the
   other way goes. Not in C++ (a volatile object there is read and written plainly). MCC_NOSTSEL: off. */
extern int opt_cxx;
static int opt_nostsel = -1;

static int store_select(u32 b)
{
    Block *bb = &f->blk[b];
    int side;
    if (opt_nostsel < 0)
        opt_nostsel = getenv("MCC_NOSTSEL") != 0;
    if (opt_nostsel || opt_cxx || bb->term != TERM_BR || bb->succ[0] == bb->succ[1])
        return 0;
    for (side = 0; side < 2; side++) {
        u32 t = bb->succ[side], j = bb->succ[!side], v, st, sb, n = 0, sel, nst, x;
        Block *tb = &f->blk[t];
        Ins *ti, *bi;
        if (t == b || t == 1 || tb->npreds != 1 || tb->term != TERM_JMP || tb->succ[0] != j || tb->phis || !tb->last)
            continue;
        st = tb->last;
        ti = &f->ins[st];
        if (ti->op != OP_STORE || ti->flags)
            continue;
        for (v = tb->first; v != st; v = f->ins[v].next) {
            int op = f->ins[v].op;
            if (!is_pure(op) || op == OP_FDIV || ++n > 4)
                break;
        }
        if (v != st)
            continue;
        /* B's last effect on memory: a store to the same place */
        for (sb = bb->last; sb && is_pure(f->ins[sb].op); sb = f->ins[sb].prev)
            ;
        if (!sb)
            continue;
        bi = &f->ins[sb];
        if (bi->op != OP_STORE || bi->flags || bi->mem != ti->mem || ir_resolve(f, bi->a) != ir_resolve(f, ti->a) ||
            f->ins[ir_resolve(f, bi->b)].ty != f->ins[ir_resolve(f, ti->b)].ty)
            continue;
        /* the arm's values go to B, then one store of the choice */
        for (v = tb->first; v != st; v = x) {
            x = f->ins[v].next;
            ir_remove(f, v);
            ir_append(f, b, v);
        }
        ir_remove(f, st);
        ir_remove(f, sb);
        bb = &f->blk[b];
        sel = ir_raw(f, OP_SELECT, f->ins[ir_resolve(f, ti->b)].ty, bb->arg, side == 0 ? ti->b : bi->b);
        ti = &f->ins[st]; /* (a new instruction may have moved the table) */
        bi = &f->ins[sb];
        f->ins[sel].c = side == 0 ? bi->b : ti->b;
        ir_append(f, b, sel);
        nst = ir_raw(f, OP_STORE, IT_VOID, bi->a, sel);
        bi = &f->ins[sb];
        f->ins[nst].mem = bi->mem;
        ir_append(f, b, nst);
        return 1;
    }
    return 0;
}

static int simplify_cfg(void)
{
    u32 b, v, k;
    int changed, again;
    u32 *uses = 0, nuses = 0;
    drop_unreachable();
    changed = forward_phi_blocks();
    if (opt_arch == ARCH_X64 && opt_level >= 2 && jump_thread())
        changed = 1;
    if (opt_arch == ARCH_X64 && opt_level >= 2 && jt_partial())
        changed = 1;

    do {
        again = 0;
        for (b = 1; b < f->nblk; b++) {
            Block *bb = &f->blk[b];
            u64 c;
            if (bb->term == TERM_NONE || (b != 1 && bb->npreds == 0))
                continue;
            /* branch on a constant */
            if (bb->term == TERM_BR) {
                bb->arg = ir_resolve(f, bb->arg);
                if (ir_is_const(f, bb->arg, &c)) {
                    u32 keep = bb->succ[c ? 0 : 1], drop = bb->succ[c ? 1 : 0];
                    bb->term = TERM_JMP;
                    bb->succ[0] = keep;
                    bb->arg = 0;
                    remove_edge(b, drop);
                    bb = &f->blk[b];
                    again = 1;
                }
            }
            /* jump to a block with no other predecessor: merge it in */
            while (bb->term == TERM_JMP && bb->succ[0] != b && bb->succ[0] != 1 && f->blk[bb->succ[0]].npreds == 1) {
                u32 s = bb->succ[0], n;
                Block *sb = &f->blk[s];
                while (sb->phis)
                    unlink_phi(s, sb->phis, ir_resolve(f, f->xargs[f->ins[sb->phis].a]));
                for (v = sb->first; v; v = f->ins[v].next)
                    f->ins[v].blk = b;
                if (sb->first) {
                    if (bb->last) {
                        f->ins[bb->last].next = sb->first;
                        f->ins[sb->first].prev = bb->last;
                    } else {
                        bb->first = sb->first;
                    }
                    bb->last = sb->last;
                }
                bb->term = sb->term;
                bb->arg = sb->arg;
                bb->succ[0] = sb->succ[0];
                bb->succ[1] = sb->succ[1];
                n = nsuccs(sb);
                for (k = 0; k < n; k++) {
                    u32 pi = pred_index(sb->succ[k], s);
                    f->blk[sb->succ[k]].preds[pi] = b;
                }
                sb->first = sb->last = 0;
                sb->term = TERM_NONE;
                sb->npreds = 0;
                sb->arg = 0;
                again = 1;
            }
            /* branch on a phi (or on phi != 0, phi == 0) of this otherwise empty
               block: each predecessor can decide the branch itself. One that
               supplies a constant goes straight to the right successor; one
               that ends in a jump gets its own copy of the branch. */
            if (bb->term == TERM_BR && bb->phis && (!f->ins[bb->phis].next || (!opt_dev_fn && opt_level >= 2))) {
                u32 p = bb->phis, cmp = 0, cop = OP_NE, nphi = 0, q, np;
                int inv = 0, ok = 0, under = 3, pside; /* pside: see below */ /* under: bit s, the other phis are used only beyond successor s */
                u64 ck = 0;
                for (q = bb->phis; q; q = f->ins[q].next)
                    nphi++;
                if (nphi > 1) {
                    /* several phis (a bool function inlined that also wrote through a pointer): the branch's own is
                       found from the branch */
                    u32 x = ir_resolve(f, bb->arg);
                    if (bb->first && bb->first == bb->last && x == bb->first)
                        x = ir_resolve(f, f->ins[x].a);
                    p = f->ins[x].op == OP_PHI && f->ins[x].blk == b ? x : 0;
                    under = p && nphi <= 5 ? phis_under(b, p) : 0;
                    if (!under)
                        p = 0;
                }
                if (!p) {
                } else if (!bb->first && bb->arg == p) {
                    ok = 1;
                } else if (bb->first && bb->first == bb->last && bb->arg == bb->first) {
                    Ins *ci = &f->ins[bb->first];
                    u64 z;
                    if ((ci->op == OP_NE || ci->op == OP_EQ) && ir_resolve(f, ci->a) == p &&
                        ir_is_const(f, ir_resolve(f, ci->b), &z) && z == 0) {
                        ok = 1;
                        cmp = bb->first;
                        inv = ci->op == OP_EQ;
                    } else if (!opt_dev_fn && ci->op >= OP_SLT && ci->op <= OP_UGE && ir_resolve(f, ci->a) == p &&
                               (f->ins[p].ty == IT_I32 || f->ins[p].ty == IT_I64) && ir_is_const(f, ir_resolve(f, ci->b), &z)) {
                        /* x < k and the like (a function returning -1 for failure, inlined: its result < 0) */
                        ok = 1;
                        cmp = bb->first;
                        cop = ci->op;
                        ck = z;
                    }
                }
                if (ok && !uses) {
                    uses = count_uses(&nuses);
                    bb = &f->blk[b];
                }
                /* the phi used beyond the branch too (the symbol a decoder's function returned, -1 for failure): only
                   when all those uses are beyond one successor; a predecessor sent there gets a phi of its own value
                   there, one sent to the other needs none */
                pside = -1;
                np = 0;
                if (ok && cmp && p < nuses && uses[p] > 1 && cmp < nuses && uses[cmp] == 1 && !opt_dev_fn && opt_level >= 2) {
                    int u = uses_beyond(b, p, cmp);
                    pside = u & 1 ? 0 : u & 2 ? 1 : -1;
                    if (pside < 0)
                        ok = 0;
                }
                if (ok && p < nuses && (uses[p] == 1 || pside >= 0) && (!cmp || (cmp < nuses && uses[cmp] == 1))) {
                    u32 s0 = bb->succ[0], s1 = bb->succ[1];
                    int pty = f->ins[p].ty;
                    for (k = 0; k < bb->npreds && f->ins[p].op == OP_PHI;) {
                        u32 pr = bb->preds[k], target, j, tv;
                        Block *pb = &f->blk[pr], *tb;
                        u32 arg = ir_resolve(f, f->xargs[f->ins[p].a + k]), arg0 = arg;
                        if (pr == b) {
                            k++;
                            continue;
                        }
                        if (!ir_is_const(f, arg, &c) && cop >= OP_SLT && cop <= OP_SGE && pty == IT_I32 && ir_nonneg(f, arg) &&
                            (i64)(i32)(u32)ck <= ((cop == OP_SLT || cop == OP_SGE) ? 0 : -1)) {
                            /* a value that is not negative against a bound at or below zero: decided (the -1 / byte
                               result of a decoder's symbol function) */
                            arg = ir_const(f, pty, 0x7fffffff); /* (compares as any such value would) */
                        }
                        if (!ir_is_const(f, arg, &c)) {
                            u32 cond, saved = f->cur, t;
                            if (nphi > 1 || pside >= 0 || pb->term != TERM_JMP || s0 == s1 || s0 == b || s1 == b || pty != IT_I32 ||
                                pred_index(s0, pr) != 0xffffffffU || pred_index(s1, pr) != 0xffffffffU) {
                                k++;
                                continue;
                            }
                            f->cur = pr;
                            cond = cop != OP_NE ? ir_ins(f, cop, IT_I32, arg, ir_const(f, pty, ck))
                                                : ir_ins(f, inv ? OP_EQ : OP_NE, IT_I32, arg, ir_const(f, pty, 0));
                            f->cur = saved;
                            pb = &f->blk[pr];
                            for (t = 0; t < 2; t++) {
                                target = t ? s1 : s0;
                                tb = &f->blk[target];
                                j = pred_index(target, b);
                                for (tv = tb->phis; tv; tv = f->ins[tv].next)
                                    ir_phi_add_arg(f, tv, f->xargs[f->ins[tv].a + j]);
                                ir_add_pred(f, target, pr);
                            }
                            pb = &f->blk[pr];
                            pb->term = TERM_BR;
                            pb->arg = cond;
                            pb->succ[0] = s0;
                            pb->succ[1] = s1;
                            remove_pred(b, k);
                            bb = &f->blk[b];
                            again = 1;
                            continue;
                        }
                        if (cop != OP_NE) {
                            /* the comparison of the constant, in the phi's width */
                            int w64 = pty == IT_I64;
                            i64 sa = w64 ? (i64)c : (i64)(i32)(u32)c, sb = w64 ? (i64)ck : (i64)(i32)(u32)ck;
                            u64 ua = w64 ? c : c & 0xffffffffUL, ub = w64 ? ck : ck & 0xffffffffUL;
                            switch (cop) {
                            case OP_SLT: c = sa < sb; break;
                            case OP_SLE: c = sa <= sb; break;
                            case OP_SGT: c = sa > sb; break;
                            case OP_SGE: c = sa >= sb; break;
                            case OP_ULT: c = ua < ub; break;
                            case OP_ULE: c = ua <= ub; break;
                            case OP_UGT: c = ua > ub; break;
                            default: c = ua >= ub; break;
                            }
                        } else if (inv)
                            c = !c;
                        target = c ? s0 : s1;
                        tb = &f->blk[target];
                        if (target == b || pred_index(target, pr) != 0xffffffffU || (nphi > 1 && !(under >> (c ? 1 : 0) & 1)) ||
                            (nsuccs(pb) == 2 && pb->succ[0] == pb->succ[1])) {
                            k++;
                            continue;
                        }
                        if (pside >= 0 && target == (pside ? s1 : s0) && !np) {
                            /* the first sent where the phi is used: a phi there takes its uses */
                            u32 c2, w, n2, *o2;
                            if (tb->npreds != 1) {
                                k++;
                                continue;
                            }
                            np = ir_phi(f, target, pty);
                            f->xargs[f->ins[np].a] = p;
                            for (c2 = 1; c2 < f->nblk; c2++) {
                                Block *cb = &f->blk[c2];
                                if (cb->term == TERM_NONE)
                                    continue;
                                /* (a phi's argument by the block it comes from) */
                                for (w = cb->phis; w; w = f->ins[w].next)
                                    if (w != np)
                                        for (j = 0; j < f->ins[w].b; j++)
                                            if (ir_resolve(f, f->xargs[f->ins[w].a + j]) == p && only_through(cb->preds[j], target))
                                                f->xargs[f->ins[w].a + j] = np;
                                if (!only_through(c2, target))
                                    continue;
                                for (w = cb->first; w; w = f->ins[w].next) {
                                    IR_OPS(f, &f->ins[w], o2, n2);
                                    for (j = 0; j < n2; j++)
                                        if (ir_resolve(f, o2[j]) == p)
                                            o2[j] = np;
                                    if (f->ins[w].op == OP_CALL && ir_resolve(f, f->ins[w].c) == p)
                                        f->ins[w].c = np;
                                }
                                if (cb->arg && ir_resolve(f, cb->arg) == p)
                                    cb->arg = np;
                            }
                            tb = &f->blk[target];
                        }
                        /* the new edge carries the same phi values as the edge from b */
                        j = pred_index(target, b);
                        for (tv = tb->phis; tv; tv = f->ins[tv].next)
                            ir_phi_add_arg(f, tv, tv == np ? arg0 : f->xargs[f->ins[tv].a + j]);
                        ir_add_pred(f, target, pr);
                        for (j = 0; j < nsuccs(pb); j++)
                            if (pb->succ[j] == b)
                                pb->succ[j] = target;
                        remove_pred(b, k);
                        bb = &f->blk[b];
                        again = 1;
                    }
                    if (bb->npreds == 0 && b != 1) {
                        bb->term = TERM_NONE;
                        bb->arg = 0;
                        bb->phis = 0;
                        bb->first = bb->last = 0;
                        remove_edge(b, s0);
                        remove_edge(b, s1);
                        continue;
                    }
                    bb->arg = ir_resolve(f, bb->arg);
                }
            }
            if (bb->term == TERM_BR && opt_level >= 2 && !opt_size && !opt_dev_fn && !opt_cuda && store_select(b)) {
                bb = &f->blk[b];
                changed = 1;
            }
            /* if-conversion: a branch around nothing, or to two empty arms,
               that only chooses values for phis becomes selects */
            if (bb->term == TERM_BR && bb->succ[0] != bb->succ[1] && opt_level >= 3 && !opt_size && !opt_dev_fn && hoist_arms(b)) {
                bb = &f->blk[b];
                changed = 1;
            }
            /* x86-64 host: one way of the branch goes through an empty block that other blocks come through too, the
               other way straight to the join: this branch gets an empty block of its own on that way, with the same
               values for the join's phis, and is then a branch around nothing as below (a select of two values that
               are there already). MCC_NOIFCSH: off. MCC_IFCSH=2: also when the other way is a cheap arm (the 0 of
               "i < 256 ? 0 : u[i - 256]" and of the "a == 0 ? 0 : (a <= 2 ? 1 : 2)" that follows share one block
               in ufsm's vll_dense_ctx): not the default, for in the volcomp decoder that took 4.3 G branches of 32 G
               away and added 3.7 G instructions to 177 G, the arm's selects now computed on every pass. */
            if (bb->term == TERM_BR && bb->succ[0] != bb->succ[1] && opt_level >= 3 && !opt_size && !opt_dev_fn && !opt_cuda &&
                opt_arch == ARCH_X64) {
                int side;
                if (opt_ifcsh < 0)
                    opt_ifcsh = getenv("MCC_NOIFCSH") ? 0 : getenv("MCC_IFCSH") ? atoi(getenv("MCC_IFCSH")) : 1;
                for (side = 0; side < 2 && opt_ifcsh; side++) {
                    u32 t = bb->succ[side], e = bb->succ[!side], j, n, kt, nphi = 0;
                    Block *tb = &f->blk[t], *eb = &f->blk[e];
                    if (t == b || t == 1 || tb->term != TERM_JMP || tb->first || tb->phis || tb->npreds < 2)
                        continue;
                    j = tb->succ[0];
                    if (j == t || j == b || j == 1 || !f->blk[j].phis)
                        continue;
                    if (e == j) {
                        if (pred_index(j, b) == 0xffffffffU)
                            continue;
                    } else if (!(opt_ifcsh >= 2 && eb->term == TERM_JMP && eb->succ[0] == j && !eb->phis && eb->npreds == 1 &&
                                 e != b && e != 1 && pred_index(j, b) == 0xffffffffU && cheap_block(e))) {
                        continue;
                    }
                    for (v = f->blk[j].phis; v; v = f->ins[v].next)
                        nphi++;
                    kt = pred_index(j, t);
                    if (nphi > 2 || kt == 0xffffffffU)
                        continue;
                    n = ir_new_block(f);
                    f->blk[n].term = TERM_JMP;
                    f->blk[n].succ[0] = j;
                    ir_add_pred(f, n, b);
                    f->blk[b].succ[side] = n;
                    remove_pred(t, pred_index(t, b));
                    for (v = f->blk[j].phis; v; v = f->ins[v].next)
                        ir_phi_add_arg(f, v, f->xargs[f->ins[v].a + kt]);
                    ir_add_pred(f, j, n);
                    bb = &f->blk[b];
                    break;
                }
            }
            if (bb->term == TERM_BR && bb->succ[0] != bb->succ[1]) {
                u32 t = bb->succ[0], e = bb->succ[1], j = 0, pt, pe, nphi = 0;
                Block *tb = &f->blk[t], *eb = &f->blk[e];
                int t_empty = (ifc_limit(bb->arg), tb->term == TERM_JMP) && cheap_block(t) && !tb->phis && tb->npreds == 1 && t != b;
                int e_empty = eb->term == TERM_JMP && cheap_block(e) && !eb->phis && eb->npreds == 1 && e != b;
                if (t_empty && e_empty && tb->succ[0] == eb->succ[0])
                    j = tb->succ[0];
                else if (t_empty && tb->succ[0] == e)
                    j = e;
                else if (e_empty && eb->succ[0] == t)
                    j = t;
                if (j && j != b && j != 1 && f->blk[j].phis && !opt_dev_fn && !opt_size) {
                    /* A test of something just loaded, used for nothing else: as a branch, what follows
                       can start on a guess while the load is on its way; a select would make everything
                       after it wait for the load. */
                    Ins *ci = &f->ins[bb->arg];
                    u32 ld = 0;
                    if (ci->op == OP_LOAD)
                        ld = bb->arg;
                    else if (ci->op >= OP_EQ && ci->op <= OP_UGE)
                        ld = f->ins[ci->a].op == OP_LOAD ? ci->a : f->ins[ci->b].op == OP_LOAD ? ci->b : 0;
                    if (ld && !uses) {
                        uses = count_uses(&nuses);
                        bb = &f->blk[b];
                    }
                    if (ld && ld < nuses && uses[ld] == 1 && bb->arg < nuses && uses[bb->arg] == 1)
                        j = 0;
                }
                if (j && j != b && j != 1 && f->blk[j].phis) {
                    Block *jb = &f->blk[j];
                    pt = pred_index(j, j == t ? b : t);
                    pe = pred_index(j, j == e ? b : e);
                    for (v = jb->phis; v; v = f->ins[v].next)
                        nphi++;
                    if (nphi <= (opt_dev_fn ? 4U : 2U) && pt != 0xffffffffU && pe != 0xffffffffU && pt != pe) {
                        u32 cond = bb->arg, keep = j == t ? pt : j == e ? pe : pt, drop = keep == pt ? pe : pt;
                        u32 arm, nx2;
                        /* what the arms compute is now computed either way */
                        for (arm = 0; arm < 2; arm++) {
                            u32 ab = arm ? e : t;
                            if (ab == j)
                                continue;
                            for (v = f->blk[ab].first; v; v = nx2) {
                                nx2 = f->ins[v].next;
                                ir_remove(f, v);
                                ir_append(f, b, v);
                            }
                        }
                        for (v = jb->phis; v; v = f->ins[v].next) {
                            Ins *pi = &f->ins[v];
                            u32 vt = ir_resolve(f, f->xargs[pi->a + pt]), ve = ir_resolve(f, f->xargs[pi->a + pe]), sel;
                            u64 ct, ce;
                            int cop = f->ins[cond].op;
                            int is_bool = (cop >= OP_EQ && cop <= OP_UGE) || (cop >= OP_FEQ && cop <= OP_FGE);
                            if (vt == ve) {
                                sel = vt;
                            } else if (is_bool && pi->ty == IT_I32 && ir_is_const(f, vt, &ct) && ir_is_const(f, ve, &ce) &&
                                       ct == 1 && ce == 0) {
                                sel = cond; /* cond ? 1 : 0 */
                            } else if (is_bool && pi->ty == IT_I32 && ir_is_const(f, vt, &ct) && ir_is_const(f, ve, &ce) &&
                                       ct == 0 && ce == 1) {
                                u32 saved = f->cur;
                                f->cur = b;
                                sel = ir_ins(f, OP_EQ, IT_I32, cond, ir_const(f, IT_I32, 0));
                                f->cur = saved;
                            } else if (is_bool && pi->ty == IT_I32 &&
                                       ((ir_is_const(f, vt, &ct) && ct == 1 && ir_is_bool(f, ve, 3)) ||
                                        (ir_is_const(f, ve, &ce) && ce == 0 && ir_is_bool(f, vt, 3)))) {
                                /* truth values: cond ? 1 : x is cond | x, cond ? x : 0 is cond & x */
                                u32 saved = f->cur;
                                int isor = ir_is_const(f, vt, &ct);
                                f->cur = b;
                                sel = ir_ins(f, isor ? OP_OR : OP_AND, IT_I32, cond, isor ? ve : vt);
                                f->cur = saved;
                            } else {
                                sel = ir_raw(f, OP_SELECT, pi->ty, cond, vt);
                                f->ins[sel].c = ve;
                                ir_append(f, b, sel);
                            }
                            pi = &f->ins[v];
                            f->xargs[pi->a + keep] = sel;
                        }
                        /* b now jumps straight to j along the edge kept */
                        bb = &f->blk[b];
                        jb = &f->blk[j];
                        jb->preds[keep] = b;
                        bb->term = TERM_JMP;
                        bb->arg = 0;
                        bb->succ[0] = j;
                        if (j != t) {
                            tb = &f->blk[t];
                            tb->term = TERM_NONE;
                            tb->npreds = 0;
                        }
                        if (j != e) {
                            eb = &f->blk[e];
                            eb->term = TERM_NONE;
                            eb->npreds = 0;
                        }
                        remove_pred(j, drop);
                        bb = &f->blk[b];
                        again = 1;
                    }
                }
            }
            /* device code: a branch to a block that does little and branches again, one of its ways being a
               way of this branch too, becomes one branch on both conditions (a && b, a || b): fewer blocks
               for the GPU's assembler, as NVIDIA's compiler leaves it */
            if (opt_dev_fn && !opt_nochain && bb->term == TERM_BR && bb->succ[0] != bb->succ[1]) {
                int side;
                for (side = 0; side < 2; side++) {
                    u32 t = bb->succ[side], x = bb->succ[!side], y, c1, c2, n1, n2, nc, saved, px, pt, nx2;
                    Block *tb = &f->blk[t];
                    int tside, ok = 1, o1, o2;
                    if (t == b || t == 1 || x == t || tb->term != TERM_BR || tb->npreds != 1 || tb->phis ||
                        tb->succ[0] == tb->succ[1] || !chain_block(t))
                        continue;
                    if (tb->succ[0] == x)
                        tside = 1;
                    else if (tb->succ[1] == x)
                        tside = 0;
                    else
                        continue;
                    y = tb->succ[tside];
                    if (y == t || y == b || y == x || pred_index(y, b) != 0xffffffffU)
                        continue;
                    c1 = ir_resolve(f, bb->arg);
                    c2 = ir_resolve(f, tb->arg);
                    o1 = f->ins[c1].op;
                    o2 = f->ins[c2].op;
                    if (!((o1 >= OP_EQ && o1 <= OP_UGE) || (o1 >= OP_FEQ && o1 <= OP_FGE)) ||
                        !((o2 >= OP_EQ && o2 <= OP_UGE) || (o2 >= OP_FEQ && o2 <= OP_FGE)))
                        continue;
                    px = pred_index(x, b);
                    pt = pred_index(x, t);
                    if (px == 0xffffffffU || pt == 0xffffffffU)
                        continue;
                    for (v = f->blk[x].phis; v; v = f->ins[v].next)
                        if (ir_resolve(f, f->xargs[f->ins[v].a + px]) != ir_resolve(f, f->xargs[f->ins[v].a + pt]))
                            ok = 0;
                    if (!ok)
                        continue;
                    for (v = tb->first; v; v = nx2) {
                        nx2 = f->ins[v].next;
                        ir_remove(f, v);
                        ir_append(f, b, v);
                    }
                    saved = f->cur;
                    f->cur = b;
                    n1 = side == 0 ? c1 : ir_ins(f, OP_EQ, IT_I32, c1, ir_const(f, IT_I32, 0));
                    n2 = tside == 0 ? c2 : ir_ins(f, OP_EQ, IT_I32, c2, ir_const(f, IT_I32, 0));
                    nc = ir_ins(f, OP_AND, IT_I32, n1, n2);
                    f->cur = saved;
                    bb = &f->blk[b];
                    tb = &f->blk[t];
                    bb->arg = nc;
                    bb->succ[0] = y;
                    bb->succ[1] = x;
                    f->blk[y].preds[pred_index(y, t)] = b;
                    remove_pred(x, pred_index(x, t));
                    tb->term = TERM_NONE;
                    tb->arg = 0;
                    tb->npreds = 0;
                    tb->first = tb->last = 0;
                    bb = &f->blk[b];
                    again = 1;
                    break;
                }
            }
            /* an empty block that only jumps on: route its predecessors past it */
            if (bb->term == TERM_JMP && !bb->first && !bb->phis && b != 1 && bb->succ[0] != b) {
                u32 s = bb->succ[0];
                Block *sb = &f->blk[s];
                if (!sb->phis) {
                    while (bb->npreds) {
                        u32 pr = bb->preds[0], j;
                        Block *pb = &f->blk[pr];
                        for (j = 0; j < nsuccs(pb); j++)
                            if (pb->succ[j] == b)
                                pb->succ[j] = s;
                        if (pb->term == TERM_BR && pb->succ[0] == pb->succ[1]) {
                            pb->term = TERM_JMP;
                            pb->arg = 0;
                        } else {
                            ir_add_pred(f, s, pr);
                        }
                        remove_pred(b, 0);
                    }
                    bb->term = TERM_NONE;
                    remove_pred(s, pred_index(s, b));
                    again = 1;
                } else if (bb->npreds == 1 && pred_index(s, bb->preds[0]) == 0xffffffffU) {
                    u32 pr = bb->preds[0], j;
                    Block *pb = &f->blk[pr];
                    for (j = 0; j < nsuccs(pb); j++)
                        if (pb->succ[j] == b)
                            pb->succ[j] = s;
                    sb->preds[pred_index(s, b)] = pr;
                    bb->npreds = 0;
                    bb->term = TERM_NONE;
                    again = 1;
                }
            }
        }
        if (again) {
            /* loops cut off from the entry still have predecessors: sweep
               away whatever can no longer be reached */
            u32 *stack = (u32 *)xmalloc(f->nblk * sizeof(u32)), sp = 0;
            for (b = 1; b < f->nblk; b++)
                f->blk[b].flag = 0;
            stack[sp++] = 1;
            f->blk[1].flag = 1;
            while (sp) {
                Block *xb = &f->blk[stack[--sp]];
                u32 n = nsuccs(xb);
                for (k = 0; k < n; k++) {
                    if (!f->blk[xb->succ[k]].flag) {
                        f->blk[xb->succ[k]].flag = 1;
                        stack[sp++] = xb->succ[k];
                    }
                }
            }
            for (b = 1; b < f->nblk; b++) {
                Block *xb = &f->blk[b];
                u32 n = nsuccs(xb), s0 = xb->succ[0], s1 = xb->succ[1];
                if (xb->flag || xb->term == TERM_NONE)
                    continue;
                xb->term = TERM_NONE;
                xb->arg = 0;
                if (n >= 1 && f->blk[s0].flag)
                    remove_pred(s0, pred_index(s0, b));
                if (n == 2 && f->blk[s1].flag)
                    remove_pred(s1, pred_index(s1, b));
            }
            for (b = 1; b < f->nblk; b++) {
                Block *xb = &f->blk[b];
                if (!xb->flag && xb->term == TERM_NONE && (xb->first || xb->phis || xb->npreds)) {
                    for (v = xb->first; v; v = k) {
                        k = f->ins[v].next;
                        f->ins[v].blk = 0;
                        f->ins[v].prev = f->ins[v].next = 0;
                    }
                    xb->first = xb->last = 0;
                    xb->phis = 0;
                    xb->npreds = 0;
                }
                xb->flag = 0;
            }
            free(stack);
            changed = 1;
            free(uses);
            uses = 0;
        }
    } while (again);
    free(uses);
    return changed;
}

/* For the PTX back end, after it has decided comparisons (range_fold): what is now made of constants is folded,
   a branch on a constant goes one way, and what cannot be reached goes. Returns whether anything changed. */
int opt_dev_cleanup(Func *fn)
{
    u32 k, v, nx;
    int changed = 0, round;
    f = fn;
    for (round = 0; round < 2; round++) {
        compute_dom();
        for (k = 0; k < nrpo; k++) {
            for (v = f->blk[rpo[k]].first; v; v = nx) {
                Ins *i = &f->ins[v];
                u32 *ops, nops, o, r;
                u64 c;
                nx = i->next;
                if ((i->op < OP_ADD || i->op >= OP_ASMOUT) && i->op != OP_SELECT)
                    continue;
                IR_OPS(f, i, ops, nops);
                if (!nops)
                    continue;
                /* (one side decided is enough for and / or of an integer: x & 0, x | 0. A guard (row < M && k < K)
                   whose row a range already put past M is "0 & (k < K)": papyrus' GEMM of one row kept the loads of
                   its 127 others, 3720 instructions and 226 registers where ptxas has 936 and 40) */
                if ((i->op == OP_AND || i->op == OP_OR) && nops == 2 && i->ty != IT_F32 && i->ty != IT_F64) {
                    u32 a0 = ir_resolve(f, ops[0]), a1 = ir_resolve(f, ops[1]);
                    int c0 = ir_is_const(f, a0, &c), z0 = c0 && c == 0, z1;
                    u64 c1v;
                    z1 = ir_is_const(f, a1, &c1v) && c1v == 0;
                    r = 0;
                    if (i->op == OP_AND && (z0 || z1))
                        r = z0 ? a0 : a1;
                    else if (i->op == OP_OR && (z0 || z1))
                        r = z0 ? a1 : a0;
                    if (r && f->ins[r].ty == i->ty && r != v) {
                        ir_replace(f, v, r);
                        changed = 1;
                        continue;
                    }
                }
                for (o = 0; o < nops; o++)
                    if (!ir_is_const(f, ir_resolve(f, ops[o]), &c))
                        break;
                if (o < nops && !(i->op == OP_SELECT && ir_is_const(f, ir_resolve(f, i->a), &c)))
                    continue;
                if (i->op == OP_SELECT) {
                    ir_is_const(f, ir_resolve(f, i->a), &c); /* (c was the last operand's) */
                    r = ir_resolve(f, c ? i->b : i->c);
                } else {
                    for (o = 0; o < nops; o++)
                        ops[o] = ir_resolve(f, ops[o]);
                    r = ir_fold_at(f, v);
                }
                if (r && r != v) {
                    ir_replace(f, v, r);
                    changed = 1;
                }
            }
        }
        ir_resolve_all(f);
        if (!simplify_cfg())
            break;
        changed = 1;
        ir_resolve_all(f);
    }
    return changed;
}

/* ---- loop-invariant code motion ---- */

static int defined_outside(u32 v, const u32 *mark, u32 h)
{
    Ins *i = &f->ins[v];
    if (!i->blk)
        return i->op == OP_CONST || i->op == OP_FCONST || i->op == OP_ADDR || i->op == OP_SLOT;
    return mark[i->blk] != h;
}


/* a new preheader runs as often as the blocks that enter it, and no more
   often than the loop's header */
static void preheader_freq(u32 n, u32 h)
{
    u32 p;
    u64 sum = 0;
    if (!f->blk[h].freq)
        return;
    for (p = 0; p < f->blk[n].npreds; p++) {
        u32 q = f->blk[f->blk[n].preds[p]].freq;
        if (!q)
            return;
        sum += q - 1;
    }
    if (sum > f->blk[h].freq - 1)
        sum = f->blk[h].freq - 1;
    f->blk[n].freq = (u32)sum + 1;
}

/* Device code: the sums in loops are put in the order of how deep in loops their terms are worked out, so
   that what does not change in a loop is one sum (which licm then moves out as one value), and the terms that
   the unrolled copies of a body share are added first, in the same order (which gvn then makes one). */
static int dev_reassoc(void)
{
    u32 *depth, *stamp, *stack, *nuse, k, p, v, q, sp, nloop = 0;
    u8 *inner;
    int changed = 0;
    compute_dom();
    depth = (u32 *)xmalloc(cap_blocks * 3 * sizeof(u32));
    stamp = depth + cap_blocks;
    stack = stamp + cap_blocks;
    memset(depth, 0, cap_blocks * 2 * sizeof(u32));
    for (k = 0; k < nrpo; k++) {
        u32 h = rpo[k];
        Block *hb = &f->blk[h];
        sp = 0;
        for (p = 0; p < hb->npreds; p++) {
            u32 x = hb->preds[p];
            if (x < cap_blocks && rpo_num[x] != 0xffffffffU && dominates(h, x))
                stack[sp++] = x;
        }
        if (!sp)
            continue;
        nloop++;
        stamp[h] = nloop;
        depth[h]++;
        while (sp) {
            u32 x = stack[--sp];
            if (stamp[x] == nloop)
                continue;
            stamp[x] = nloop;
            depth[x]++;
            for (p = 0; p < f->blk[x].npreds; p++)
                if (sp < cap_blocks && stamp[f->blk[x].preds[p]] != nloop)
                    stack[sp++] = f->blk[x].preds[p];
        }
    }
    if (!nloop) {
        free(depth);
        return 0;
    }
    nuse = (u32 *)xmalloc((size_t)f->nins * sizeof(u32));
    inner = (u8 *)xmalloc(f->nins);
    memset(nuse, 0, (size_t)f->nins * sizeof(u32));
    memset(inner, 0, f->nins);
    for (k = 0; k < nrpo; k++) {
        Block *bb = &f->blk[rpo[k]];
        if (bb->arg)
            nuse[ir_resolve(f, bb->arg)]++;
        for (p = 0; p < 2; p++)
            for (v = p ? bb->first : bb->phis; v; v = f->ins[v].next) {
                u32 n = ir_opcount(f, v);
                for (q = 0; q < n; q++)
                    nuse[*ir_opref(f, v, q)]++;
            }
    }
#define SUMTERM(o, i) (f->ins[o].op == OP_ADD && f->ins[o].ty == (i)->ty && f->ins[o].blk && nuse[o] == 1 && \
                       depth[f->ins[o].blk] == depth[(i)->blk])
    for (k = 0; k < nrpo; k++)
        for (v = f->blk[rpo[k]].first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            if (i->op != OP_ADD || (i->ty != IT_I32 && i->ty != IT_I64) || !depth[i->blk])
                continue;
            if (SUMTERM(i->a, i))
                inner[i->a] = 1;
            if (SUMTERM(i->b, i))
                inner[i->b] = 1;
        }
    for (k = 0; k < nrpo; k++) {
        u32 nx;
        for (v = f->blk[rpo[k]].first; v; v = nx) {
            Ins *i = &f->ins[v];
            u32 leaf[16], rank[16], todo[16], nl = 0, nt = 0, t, lo, hi, n0 = f->nins;
            u64 csum = 0, c;
            int ty = i->ty, many = 0, sorted = 1;
            nx = i->next;
            if (v >= n0 || i->op != OP_ADD || (ty != IT_I32 && ty != IT_I64) || !depth[i->blk] || inner[v])
                continue;
            todo[nt++] = i->b;
            todo[nt++] = i->a;
            while (nt && !many) {
                u32 o = todo[--nt];
                if (o < n0 && inner[o]) {
                    if (nt + 2 > 16) {
                        many = 1;
                        break;
                    }
                    todo[nt++] = f->ins[o].b;
                    todo[nt++] = f->ins[o].a;
                } else if (ir_is_const(f, o, &c)) {
                    csum += c;
                } else if (nl == 16) {
                    many = 1;
                } else {
                    leaf[nl] = o;
                    rank[nl++] = f->ins[o].blk ? depth[f->ins[o].blk] : 0;
                }
            }
            if (many || nl < 3)
                continue;
            lo = hi = rank[0];
            for (p = 1; p < nl; p++) {
                if (rank[p] < lo)
                    lo = rank[p];
                if (rank[p] > hi)
                    hi = rank[p];
            }
            if (lo == hi)
                continue;
            /* by rank, and within it by number */
            for (p = 1; p < nl; p++) {
                u32 lv = leaf[p], lr = rank[p];
                for (q = p; q && (rank[q - 1] > lr || (rank[q - 1] == lr && leaf[q - 1] > lv)); q--) {
                    leaf[q] = leaf[q - 1];
                    rank[q] = rank[q - 1];
                    sorted = 0;
                }
                leaf[q] = lv;
                rank[q] = lr;
            }
            (void)sorted;
            t = leaf[0];
            for (p = 1; p < nl; p++) {
                if (p == nl - 1 && !csum)
                    break;
                t = ir_raw(f, OP_ADD, ty, t, leaf[p]);
                ir_insert_before(f, v, t);
            }
            i = &f->ins[v];
            i->a = t;
            {
                u32 kv_ = csum ? ir_const(f, ty, csum) : leaf[nl - 1]; /* (first: a new constant may move the table i points into) */
                i = &f->ins[v];
                i->b = kv_;
            }
            changed = 1;
        }
    }
#undef SUMTERM
    free(inner);
    free(nuse);
    free(depth);
    return changed;
}

/* ---- || and && chains regrouped (after licm): an or (and) of truth values in block b whose leaves are partly
   made outside b becomes or(or of those, or of the rest), so licm can take the first part out of the loop; and
   x < 0 || x >= k (x >= 0 && x < k), k >= 0 a constant, is the one unsigned x >= k (x < k). ---- */
#define RG_MAX 16
static u32 *rg_uses;

static int rg_collect(u32 v, int op, u32 b, u32 *lv, u32 n, int root)
{
    Ins *i = &f->ins[v];
    if (n > RG_MAX)
        return n;
    if (i->op == op && i->ty == IT_I32 && i->blk == b && (root || rg_uses[v] == 1)) {
        n = (u32)rg_collect(i->a, op, b, lv, n, 0);
        return rg_collect(i->b, op, b, lv, n, 0);
    }
    if (n < RG_MAX)
        lv[n] = v;
    return (int)(n + 1);
}

/* x < 0 (low = 1) or x >= k (k >= 0: low = 0, *k) for the or; for the and x >= 0 (low = 1), x < k */
static u32 rg_bound(u32 v, int isand, int *low, i64 *k)
{
    Ins *i = &f->ins[v];
    u64 c;
    int t;
    if (i->op < OP_SLT || i->op > OP_SGE || !ir_is_const(f, i->b, &c))
        return 0;
    t = f->ins[i->a].ty;
    if (t != IT_I32 && t != IT_I64)
        return 0;
    if (t == IT_I32)
        c = (u64)(i64)(i32)(u32)c;
    if (!isand) {
        if ((i->op == OP_SLT && (i64)c == 0) || (i->op == OP_SLE && (i64)c == -1)) {
            *low = 1;
            return i->a;
        }
        if ((i->op == OP_SGE && (i64)c >= 0) || (i->op == OP_SGT && (i64)c >= -1)) {
            *low = 0;
            *k = i->op == OP_SGE ? (i64)c : (i64)c + 1;
            return i->a;
        }
    } else {
        if ((i->op == OP_SGE && (i64)c == 0) || (i->op == OP_SGT && (i64)c == -1)) {
            *low = 1;
            return i->a;
        }
        if ((i->op == OP_SLT && (i64)c >= 0) || (i->op == OP_SLE && (i64)c >= -1)) {
            *low = 0;
            *k = i->op == OP_SLT ? (i64)c : (i64)c + 1;
            return i->a;
        }
    }
    return 0;
}

static int bool_regroup(void)
{
    u32 b, v, k, n, *ops, nx;
    int changed = 0;
    rg_uses = (u32 *)xmalloc((f->nins + 1) * sizeof(u32));
    memset(rg_uses, 0, (f->nins + 1) * sizeof(u32));
    for (b = 1; b < f->nblk; b++) {
        for (v = f->blk[b].phis; v; v = f->ins[v].next) {
            IR_OPS(f, &f->ins[v], ops, n);
            for (k = 0; k < n; k++)
                rg_uses[ops[k]]++;
        }
        for (v = f->blk[b].first; v; v = f->ins[v].next) {
            IR_OPS(f, &f->ins[v], ops, n);
            for (k = 0; k < n; k++)
                rg_uses[ops[k]]++;
            if (f->ins[v].op == OP_CALL)
                rg_uses[f->ins[v].c]++;
        }
        if (f->blk[b].arg)
            rg_uses[f->blk[b].arg]++;
    }
    for (b = 1; b < f->nblk; b++) {
        for (v = f->blk[b].first; v; v = nx) {
            Ins *i = &f->ins[v];
            u32 lv[RG_MAX + 1], out[RG_MAX], in[RG_MAX], nout = 0, nin = 0, nl, j, x, y, acc;
            int op = i->op, isand = op == OP_AND, users_same = 0;
            nx = i->next;
            if ((op != OP_OR && op != OP_AND) || i->ty != IT_I32)
                continue;
            /* only roots: not itself one link of a larger chain of the same operation in this block */
            for (x = i->next; x && !users_same; x = f->ins[x].next)
                if (f->ins[x].op == op && (f->ins[x].a == v || f->ins[x].b == v) && rg_uses[v] == 1)
                    users_same = 1;
            if (users_same)
                continue;
            nl = (u32)rg_collect(v, op, b, lv, 0, 1);
            if (nl < 3 || nl > RG_MAX)
                continue;
            for (j = 0; j < nl; j++)
                if (!ir_is_bool(f, lv[j], 3))
                    break;
            if (j < nl)
                continue;
            /* pairs of bounds of one value: one unsigned comparison */
            for (x = 0; x < nl; x++) {
                int lx, ly;
                i64 kx = 0, ky = 0;
                u32 vx, vy;
                if (!lv[x] || !(vx = rg_bound(lv[x], isand, &lx, &kx)))
                    continue;
                for (y = 0; y < nl; y++) {
                    if (y == x || !lv[y] || !(vy = rg_bound(lv[y], isand, &ly, &ky)) || vy != vx || lx == ly)
                        continue;
                    {
                        i64 kk = lx ? ky : kx;
                        u32 c = ir_raw(f, isand ? OP_ULT : OP_UGE, IT_I32, vx, ir_const(f, f->ins[vx].ty, (u64)kk));
                        ir_insert_before(f, v, c);
                        lv[x] = c;
                        lv[y] = 0;
                        changed = 1;
                    }
                    break;
                }
            }
            for (j = 0; j < nl; j++) {
                if (!lv[j])
                    continue;
                if (f->ins[lv[j]].blk != b && f->ins[lv[j]].op != OP_CONST)
                    out[nout++] = lv[j];
                else
                    in[nin++] = lv[j];
            }
            if (nout < 2 && !changed)
                continue;
            if (nout >= 2 || (nout && nin))
                changed = 1;
            acc = 0;
            for (j = 0; j < nout; j++) {
                if (!acc) {
                    acc = out[j];
                    continue;
                }
                x = ir_raw(f, op, IT_I32, acc, out[j]);
                ir_insert_before(f, v, x);
                acc = x;
            }
            for (j = 0; j < nin; j++) {
                if (!acc) {
                    acc = in[j];
                    continue;
                }
                x = ir_raw(f, op, IT_I32, acc, in[j]);
                ir_insert_before(f, v, x);
                acc = x;
            }
            ir_replace(f, v, acc);
        }
    }
    free(rg_uses);
    if (changed) {
        ir_resolve_all(f);
        opt_dce(f);
    }
    return changed;
}

/* x86-64 host: a pure math call (IF_PURE) neither writes memory nor stops a load's hoisting, and one of loop-invariant
   arguments that every trip makes goes before the loop (clang: readnone calls). MCC_NOPURELICM: off */
static int opt_nopurelicm = -1;

static int opt_licmcalls = -1;
#define LICM_STORES 48 /* the stores of a loop that are remembered (16 without roots) */
#define LICM_WHOLE 0xff /* store_mem: a write of unknown length */

/* Device code: loops are hoisted from (without MCC_LICM) when what they carry round is no more than opt_licm_phi values
   (the phis of the loop's head): a loop of many accumulators (conv_fwd_f4v_k's 224 MMAs) has no registers to spare for
   values worked out before it, and spills with them, where a loop of few (conv_fwd_s2_f8_k: 32) recomputed each trip
   its addresses' 64-bit parts, divisions by constants and lane numbers (664 SASS instructions in its MMA loop against
   nvcc's 218; hoisted, 270). MCC_LICMPHI=N; 0 (the default): no device loop hoisted from. Off because the GPU did not follow the
   counts: on an RTX 4060, at 16, conv_fwd_s2_f8_k ran as fast as without and bwd_data_s2_f4_k<4,8> 31 % slower. */
#ifndef LICM_PHI_DEFAULT
#define LICM_PHI_DEFAULT 0
#endif
int opt_licm_phi = -1;
int opt_licm_cost = -1; /* MCC_LICMCOST=0: every pure value of a device loop may go (see licm) */

/* Device code, the default (no MCC_LICM, no MCC_LICMPHI): the one thing taken out of loops is a load, with what makes
   its address, from a loop that writes no memory and calls nothing but arithmetic, in a block every trip runs. The
   GPU's assembler does not do this (it cannot know that nothing else writes there; the program, which has no
   __syncthreads in the loop, says so), and NVIDIA's front end does: ufsm's k_attn_dq and k_attn_dkv read their
   thread's 96 values of q and of the gradient from shared memory again for each of a tile's 32 keys, 5.8 ms where
   nvcc's kernel, which holds them in registers (225 of them), took 2.7. Up to DEVLOAD_MAX loads of a loop, and none
   where they and what the loop carries round are more than DEVLOAD_REGS values: a kernel that runs out of registers
   loses more than the loads cost. MCC_NODEVLOAD: off; MCC_DEVLOAD=N: N in place of DEVLOAD_MAX. */
#define DEVLOAD_MAX 128
#define DEVLOAD_REGS 176
static int licm_devload;
static u8 *dl_inv;
static u32 dl_n;

/* v, which is made in the loop of head h from what does not change in it, and what it is made of: before the loop */
static void dl_hoist(u32 v, const u32 *mark, u32 h, u32 pre, int depth)
{
    Ins *i = &f->ins[v];
    u32 *ops, n, q;
    if (v >= dl_n || !dl_inv[v] || !i->blk || mark[i->blk] != h || depth > 48)
        return;
    IR_OPS(f, i, ops, n);
    for (q = 0; q < n; q++)
        dl_hoist(ir_resolve(f, ops[q]), mark, h, pre, depth + 1);
    dl_inv[v] = 0;
    ir_remove(f, v);
    ir_append(f, pre, v);
}

static int licm(void)
{
    u32 *mark, *stack, k, j, p, v, nx, sp, nblk0 = f->nblk;
    int any_replaced = 0;
    if (opt_nopurelicm < 0)
        opt_nopurelicm = getenv("MCC_NOPURELICM") != 0;
    if (opt_licmcalls < 0)
        opt_licmcalls = getenv("MCC_NOLICMROOT") ? 2 : getenv("MCC_LICMCALLS") != 0; /* (MCC_NOLICMROOT: licm without roots) */
    compute_dom();
    alias_prepare();
    if (opt_licmcalls == 2)
        al_on = 0;
    mark = (u32 *)xmalloc(cap_blocks * 2 * sizeof(u32));
    stack = mark + cap_blocks;
    memset(mark, 0, cap_blocks * sizeof(u32));

    /* inner loops first: their headers come later in reverse postorder */
    for (k = nrpo; k-- > 0;) {
        u32 h = rpo[k], pre = 0, noutside = 0;
        u32 store_addr[LICM_STORES], nstores = 0, deref[24], nderef = 0, exiting[8], nexiting = 0;
        u8 store_mem[LICM_STORES], deref_size[24];
        u32 hoisted[32], nhoisted = 0;
        int clobbers_all = 0, replaced = 0, has_call = 0;
        Block *hb = &f->blk[h];

        if (opt_dev_fn && !opt_dolicm && !licm_devload) {
            int nph = 0;
            for (v = hb->phis; v && nph <= opt_licm_phi; v = f->ins[v].next)
                nph++;
            if (nph > opt_licm_phi)
                continue;
        }
        sp = 0;
        for (p = 0; p < hb->npreds; p++) {
            u32 q = hb->preds[p];
            if (q < cap_blocks && rpo_num[q] != 0xffffffffU && dominates(h, q))
                stack[sp++] = q;
        }
        if (!sp)
            continue;
        mark[h] = h;
        while (sp) {
            u32 x = stack[--sp];
            if (mark[x] == h)
                continue;
            mark[x] = h;
            for (p = 0; p < f->blk[x].npreds; p++)
                if (sp < cap_blocks)
                    stack[sp++] = f->blk[x].preds[p];
        }
        for (p = 0; p < hb->npreds; p++) {
            if (mark[hb->preds[p]] != h) {
                pre = hb->preds[p];
                noutside++;
            }
        }
        if (noutside == 0)
            continue;
        if (noutside > 1) {
            /* entered from several places: they meet in a new preheader,
               which takes over the entry values of the header's phis */
            u32 n, w, first;
            if (f->nblk + 1 >= cap_blocks)
                continue;
            n = ir_new_block(f);
            hb = &f->blk[h];
            f->blk[n].term = TERM_JMP;
            f->blk[n].succ[0] = h;
            for (p = 0; p < hb->npreds; p++) {
                u32 q = hb->preds[p], s;
                if (mark[q] == h)
                    continue;
                ir_add_pred(f, n, q);
                for (s = 0; s < 2; s++)
                    if (f->blk[q].succ[s] == h && (s == 0 || f->blk[q].term == TERM_BR))
                        f->blk[q].succ[s] = n;
            }
            for (v = hb->phis; v; v = f->ins[v].next) {
                u32 same = 0, merged, j2 = 0;
                int differ = 0;
                for (p = 0; p < hb->npreds; p++) {
                    u32 a = f->xargs[f->ins[v].a + p];
                    if (mark[hb->preds[p]] == h)
                        continue;
                    if (same && a != same)
                        differ = 1;
                    same = a;
                }
                merged = same;
                if (differ) {
                    merged = ir_phi(f, n, f->ins[v].ty);
                    for (p = 0; p < hb->npreds; p++)
                        if (mark[hb->preds[p]] != h)
                            f->xargs[f->ins[merged].a + j2++] = f->xargs[f->ins[v].a + p];
                }
                w = 0;
                first = 1;
                for (p = 0; p < hb->npreds; p++) {
                    u32 *args = &f->xargs[f->ins[v].a];
                    if (mark[hb->preds[p]] == h) {
                        args[w++] = args[p];
                    } else if (first) {
                        args[w++] = merged;
                        first = 0;
                    }
                }
                f->ins[v].b = w;
            }
            w = 0;
            first = 1;
            for (p = 0; p < hb->npreds; p++) {
                if (mark[hb->preds[p]] == h) {
                    hb->preds[w++] = hb->preds[p];
                } else if (first) {
                    hb->preds[w++] = n;
                    first = 0;
                }
            }
            hb->npreds = w;
            mark[n] = 0;
            rpo_num[n] = 0xffffffffU;
            preheader_freq(n, h);
            pre = n;
        } else if (f->blk[pre].term != TERM_JMP) {
            /* give the loop a preheader of its own */
            u32 n, s;
            if (f->nblk + 1 >= cap_blocks)
                continue;
            n = ir_new_block(f);
            hb = &f->blk[h];
            f->blk[n].term = TERM_JMP;
            f->blk[n].succ[0] = h;
            ir_add_pred(f, n, pre);
            hb->preds[pred_index(h, pre)] = n;
            for (s = 0; s < 2; s++)
                if (f->blk[pre].succ[s] == h)
                    f->blk[pre].succ[s] = n;
            mark[n] = 0;
            rpo_num[n] = 0xffffffffU;
            preheader_freq(n, h);
            pre = n;
        }
        /* what does the loop write? */
        for (j = k; j < nrpo; j++) {
            u32 b = rpo[j];
            if (mark[b] != h)
                continue;
            {
                /* blocks that can leave the loop */
                Block *xb = &f->blk[b];
                u32 ns = nsuccs(xb), s;
                int leaves = xb->term == TERM_RET;
                for (s = 0; s < ns; s++)
                    if (mark[xb->succ[s]] != h)
                        leaves = 1;
                if (leaves) {
                    if (nexiting < 8)
                        exiting[nexiting] = b;
                    nexiting++;
                }
            }
            for (v = f->blk[b].first; v; v = f->ins[v].next) {
                Ins *i = &f->ins[v];
                if (i->op == OP_CALL && licm_devload && ptx_nowrite_call(f, v)) {
                    ; /* (device code: an instruction of arithmetic) */
                } else if ((i->op == OP_CALL && !(i->flags & IF_PURE && !opt_nopurelicm)) || (i->op == OP_XI && (i->flags & XI_EFFECT))) {
                    /* A call writes only where an escaped address points (call_spares), but a load taken out of a
                       loop with calls has its value in a callee-saved register or, more often, in a stack slot read
                       after every call: no fewer loads, and a test of memory becomes a load and a test (ufsm
                       warp_w4_ref: +2 G instructions in test_spatial_augment). So such loops keep their loads,
                       unless MCC_LICMCALLS asks (for measuring). */
                    if (al_on && opt_licmcalls)
                        has_call = 1;
                    else
                        clobbers_all = 1;
                } else if (i->op == OP_MEMCPY || i->op == OP_MEMZERO || i->op == OP_VSTORE) {
                    /* a write of some length: with roots, into the object i->a is in */
                    if (!al_on || nstores == LICM_STORES || (i->op == OP_VSTORE && i->c && root_known(root_of(i->c, 0)))) {
                        clobbers_all = 1;
                    } else {
                        store_addr[nstores] = i->a;
                        store_mem[nstores++] = LICM_WHOLE;
                    }
                } else if (i->op == OP_STORE) {
                    if (nstores == (al_on ? LICM_STORES : 16)) {
                        clobbers_all = 1;
                    } else {
                        store_addr[nstores] = i->a;
                        store_mem[nstores++] = (u8)AMEM(i);
                    }
                }
            }
        }
        /* addresses the code just before the loop reads or writes: loads from
           them cannot fault */
        if (!clobbers_all) {
            u32 q = pre;
            for (j = 0; j < 2 && q; j++) {
                for (v = f->blk[q].last; v; v = f->ins[v].prev) {
                    Ins *i = &f->ins[v];
                    if (i->op == OP_CALL)
                        break;
                    if ((i->op == OP_LOAD || i->op == OP_STORE) && nderef < 24) {
                        deref[nderef] = i->a;
                        deref_size[nderef++] = (u8)mem_size(i->mem);
                    }
                }
                q = v || f->blk[q].npreds != 1 ? 0 : f->blk[q].preds[0];
            }
        }
        if (licm_devload) {
            u32 cand[DEVLOAD_MAX], ncand = 0, nph = 0, lim = getenv("MCC_DEVLOAD") ? (u32)atoi(getenv("MCC_DEVLOAD")) : DEVLOAD_MAX;
            int over = clobbers_all || nstores || has_call;
            if (lim > DEVLOAD_MAX)
                lim = DEVLOAD_MAX;
            for (v = hb->phis; v; v = f->ins[v].next)
                nph++;
            for (j = k; j < nrpo && !over; j++) {
                u32 b = rpo[j];
                int always = nexiting >= 1 && nexiting <= 8;
                if (b == pre || mark[b] != h)
                    continue;
                for (p = 0; always && p < nexiting; p++)
                    if (!dominates(b, exiting[p]))
                        always = 0;
                for (v = f->blk[b].first; v && !over; v = f->ins[v].next) {
                    Ins *i = &f->ins[v];
                    u32 *ops, n, q, a;
                    int ok = 1;
                    if (v >= dl_n)
                        continue;
                    if (is_pure(i->op)) {
                        IR_OPS(f, i, ops, n);
                        for (q = 0; q < n && ok; q++) {
                            a = ir_resolve(f, ops[q]);
                            ok = defined_outside(a, mark, h) || (a < dl_n && dl_inv[a]);
                        }
                        dl_inv[v] = (u8)ok;
                    } else if (i->op == OP_LOAD && always && !(i->flags & ~(IF_NC | IF_ALIGN | IF_PUN))) {
                        a = ir_resolve(f, i->a);
                        if (defined_outside(a, mark, h) || (a < dl_n && dl_inv[a])) {
                            if (ncand == lim)
                                over = 1;
                            else {
                                cand[ncand++] = v;
                                dl_inv[v] = 1; /* (what is read at an address made from it goes too: s[threadIdx.x][d]) */
                            }
                        }
                    }
                }
            }
            if (!over && ncand && ncand + nph <= DEVLOAD_REGS) {
                for (p = 0; p < ncand; p++) {
                    Ins *i = &f->ins[cand[p]];
                    u32 q;
                    for (q = 0; q < p; q++) {
                        Ins *o = &f->ins[cand[q]];
                        if (o->op == OP_LOAD && ir_resolve(f, o->a) == ir_resolve(f, i->a) && o->mem == i->mem && o->ty == i->ty && o->flags == i->flags)
                            break;
                    }
                    if (q < p) {
                        ir_replace(f, cand[p], cand[q]);
                        continue;
                    }
                    dl_hoist(cand[p], mark, h, pre, 0); /* (unless it went with a load that reads at it) */
                }
                any_replaced = 1;
            }
            /* (the marks are this loop's: an outer loop looks again) */
            for (j = k; j < nrpo; j++)
                if (mark[rpo[j]] == h)
                    for (v = f->blk[rpo[j]].first; v; v = f->ins[v].next)
                        if (v < dl_n)
                            dl_inv[v] = 0;
            continue;
        }
        /* the loop's blocks, then preheaders made for the loops inside it */
        for (j = k; j < nrpo + (f->nblk - nblk0); j++) {
            u32 b = j < nrpo ? rpo[j] : nblk0 + (j - nrpo);
            int always = j < nrpo && nexiting >= 1 && nexiting <= 8; /* does b run in every trip around the loop? */
            if (b == pre || mark[b] != h)
                continue;
            for (p = 0; always && p < nexiting; p++)
                if (!dominates(b, exiting[p]))
                    always = 0;
            for (v = f->blk[b].first; v; v = nx) {
                Ins *i = &f->ins[v];
                int ok;
                nx = i->next;
                if (replaced) {
                    u32 n = ir_opcount(f, v), q;
                    for (q = 0; q < n; q++)
                        *ir_opref(f, v, q) = ir_resolve(f, *ir_opref(f, v, q));
                }
                if (i->op == OP_PIN) {
                    ok = 1;
                } else if (is_pure(i->op)) {
                    ok = defined_outside(i->a, mark, h) && (ir_opcount(f, v) < 2 || defined_outside(i->b, mark, h));
                    if (ok && i->op == OP_SELECT)
                        ok = defined_outside(i->c, mark, h);
                    if (ok && opt_dev_fn && opt_dolicm >= 2) {
                        /* device code: what costs nothing where it is stays there, and does not hold a register
                           through the loop: a constant added (it goes into an address), and what is made of
                           constants alone */
                        u64 cv;
                        if ((i->op == OP_ADD || i->op == OP_SUB) && ir_is_const(f, i->b, &cv))
                            ok = 0;
                        else if (!f->ins[i->a].blk && (ir_opcount(f, v) < 2 || !f->ins[i->b].blk))
                            ok = 0;
                    }
                    if (ok && opt_dev_fn && !opt_dolicm && opt_licm_cost) {
                        /* device code (not MCC_LICM): only what costs more than an instruction where it is, a 64-bit
                           value (two registers, and its arithmetic two or more instructions: an address's sign extension
                           and product) or a division: a 32-bit sum of lane numbers costs as much in the loop as the
                           register it would hold through it (conv_bwd_w_f4_k at its cap of 96 registers spilled) */
                        int op = i->op;
                        ok = i->ty == IT_I64 || op == OP_SDIV || op == OP_UDIV || op == OP_SREM || op == OP_UREM;
                    }
                } else if (i->op == OP_CALL && (i->flags & IF_PURE) && !opt_nopurelicm && always) {
                    /* a math function of loop-invariant arguments in a block every trip runs (so it is not
                       made speculative: the loop's first trip would have called it) */
                    u32 n = ir_opcount(f, v), q;
                    ok = 1;
                    for (q = 0; ok && q < n; q++)
                        ok = defined_outside(*ir_opref(f, v, q), mark, h);
                } else if (i->op == OP_LOAD && !clobbers_all) {
                    /* only loads that cannot fault where the loop would not have:
                       fixed stack or global addresses, addresses used just
                       before the loop, and loads that every trip executes */
                    int aop = f->ins[i->a].op;
                    ok = aop == OP_SLOT || aop == OP_ADDR || always;
                    if (ok && !always) {
                        /* (fixed, but inside the object? "for (; a; a--) if (b[10000]) ..." with int b[2] reads
                           nothing when a is 0, and must not before the loop either: gcc.dg/torture/pr60115.c) */
                        const Ins *ad = &f->ins[i->a];
                        i64 off = (i32)ad->b;
                        u64 size = 0;
                        if (aop == OP_SLOT) {
                            size = f->slots[ad->a].size;
                        } else if (opt_obj && ad->a < opt_obj->nsyms) {
                            /* (its declaration's size; when units are put together at the link, what the definition
                               or the common symbol says) */
                            const ObjSym *os = &opt_obj->syms[ad->a];
                            size = os->dsize ? os->dsize : os->sec == SEC_COMMON ? os->value : os->kind == 1 ? 0 : os->size;
                        }
                        if (size && (off < 0 || (u64)off + mem_size(i->mem) > size))
                            ok = 0;
                    }
                    for (p = 0; !ok && p < nderef; p++)
                        ok = deref[p] == i->a && mem_size(i->mem) <= deref_size[p];
                    if (ok)
                        ok = defined_outside(i->a, mark, h);
                    if (ok && has_call && !call_spares(i->a))
                        ok = 0;
                    for (p = 0; ok && p < nstores; p++)
                        if (store_mem[p] == LICM_WHOLE ? !roots_apart(store_addr[p], i->a) : may_alias(store_addr[p], store_mem[p], i->a, AMEM(i)))
                            ok = 0;
                } else {
                    ok = 0;
                }
                if (ok && i->op == OP_LOAD) {
                    /* the same load may have come out of another block */
                    for (p = 0; p < nhoisted; p++) {
                        Ins *o = &f->ins[hoisted[p]];
                        if (o->a == i->a && o->mem == i->mem && o->ty == i->ty)
                            break;
                    }
                    if (p < nhoisted) {
                        ir_replace(f, v, hoisted[p]);
                        replaced = 1;
                        any_replaced = 1;
                        continue;
                    }
                    if (nhoisted < 32)
                        hoisted[nhoisted++] = v;
                }
                if (ok) {
                    ir_remove(f, v);
                    ir_append(f, pre, v);
                }
            }
        }
        /* addresses and constants that take more than one instruction to
           produce are put in registers before the loop */
        {
            u32 pin_of[6], pin_v[6], npins = 0, maxpins = clobbers_all || has_call ? 2 : 6;
            for (v = f->blk[pre].first; v; v = f->ins[v].next) {
                if (f->ins[v].op == OP_PIN && npins < maxpins) {
                    pin_of[npins] = f->ins[v].a;
                    pin_v[npins++] = v;
                }
            }
            for (j = k; j < nrpo + (f->nblk - nblk0); j++) {
                u32 b = j < nrpo ? rpo[j] : nblk0 + (j - nrpo);
                if (b == pre || mark[b] != h)
                    continue;
                for (v = f->blk[b].first; v; v = f->ins[v].next) {
                    int op = f->ins[v].op;
                    u32 n = ir_opcount(f, v), q;
                    if (op == OP_PIN || op == OP_CALL || op == OP_TLS)
                        continue; /* (the operand of OP_TLS names a symbol: it is never in a register) */
                    for (q = (op == OP_LOAD || op == OP_STORE) ? 1 : 0; q < n; q++) {
                        u32 a = *ir_opref(f, v, q), pin = 0;
                        Ins *ai = &f->ins[a];
                        u64 c = (u64)ai->a | ((u64)ai->b << 32);
                        int want = ai->op == OP_ADDR || (ai->op == OP_FCONST && c != 0) ||
                                   (ai->op == OP_CONST && c > 0xffff && (i64)c > 0 &&
                                    (op == OP_MUL || op == OP_SDIV || op == OP_UDIV || op == OP_SREM || op == OP_UREM));
                        if (!want)
                            continue;
                        for (p = 0; p < npins; p++)
                            if (pin_of[p] == a)
                                pin = pin_v[p];
                        if (!pin) {
                            if (npins == maxpins)
                                continue;
                            pin = ir_raw(f, OP_PIN, ai->ty, a, 0);
                            ir_append(f, pre, pin);
                            pin_of[npins] = a;
                            pin_v[npins++] = pin;
                        }
                        *ir_opref(f, v, q) = pin;
                    }
                }
            }
        }
    }
    free(mark);
    return any_replaced;
}

/* Debugging (MCC_SLOTCHECK): no instruction may take the address of a local that was given up. */
static void slot_check(Func *fn, const char *when)
{
    u32 b, v, k, n, *ops;
    for (b = 1; b < fn->nblk; b++) {
        int phis;
        for (phis = 1; phis >= 0; phis--)
            for (v = phis ? fn->blk[b].phis : fn->blk[b].first; v; v = fn->ins[v].next) {
                Ins *i = &fn->ins[v];
                IR_OPS(fn, i, ops, n);
                for (k = 0; k < n; k++) {
                    Ins *o = &fn->ins[ir_resolve(fn, ops[k])];
                    if (o->op == OP_SLOT && !fn->slots[o->a].size && !((i->op == OP_MEMZERO || i->op == OP_MEMCPY) && !i->c))
                        die("slot check (%s): op %d (c %u, operand %u of %u) reads the address of slot %u (+%d), which has no size", when,
                            (int)i->op, (unsigned)i->c, (unsigned)k, (unsigned)n, (unsigned)o->a, (int)(i32)o->b);
                }
            }
    }
}

static void run_passes(Func *fn);
int opt_noparamfwd; /* MCC_NOPARAMFWD: debugging */
int opt_wrapv;
u8 *opt_sym_private;
u32 opt_sym_private_n;

/* (what the passes make has no source location of its own: the line table carries on with the one before) */
/* the assumptions (OP_ASSUME) go, and what only they read; returns how many there were. The x86-64 host drops its own
   before unswitch and the vectoriser (run_passes) and everything that is not device code at the end of opt_run. A
   device function keeps them through opt_run, the stash and opt_finish: the PTX back end reads the ranges in ptx_gen
   and calls this when it has (until it does, parse.c's ptx_one calls it just before ptx_gen) */
int opt_drop_assumes(Func *fn)
{
    u32 b, v, nx;
    int n = 0;
    for (b = 1; b < fn->nblk; b++)
        for (v = fn->blk[b].first; v; v = nx) {
            nx = fn->ins[v].next;
            if (fn->ins[v].op == OP_ASSUME) {
                ir_remove(fn, v);
                fn->ins[v].op = OP_NOP;
                n++;
            }
        }
    if (n)
        opt_dce(fn);
    return n;
}

void opt_run(Func *fn)
{
    u32 saved = ir_loc;
    ir_loc = 0;
    run_passes(fn);
    if (!opt_dev_fn)
        opt_drop_assumes(fn); /* (no back end knows them; device code: see opt_drop_assumes) */
    ir_loc = saved;
}

static void finish_passes(Func *fn);
static int fuse_sincos(void);
static int sink_calls(void);
static int unselect_calls(void);

static void addr_shape(Func *fn);
static void iv_widen(Func *fn);
static void unswitch(Func *fn);
static void peel_loops(Func *fn);
static int range_apply(void);

/* x86-64 host, before selection: a branch on whether a flag is still set that several tests may have cleared,
       int inside = 1; for (d = 0; d < 3; d++) if (v[d] < 0 || v[d] > P - 1) inside = 0; ... if (!inside) continue;
   is, after if-conversion, a chain select(c3, 0, select(c2, 0, c1 == 0)) compared with 0: every test made into 0 / 1,
   or-ed, selected and tested (ufsm's warp_phase_ref / warp_w4_ref: 27 instructions a voxel, where a branch per
   test is 12). The chain is 0 exactly when one of the tests holds, so the branch is given their or, which the
   selector turns into a branch per test (x64.c, FUSE_BR2). Only chains used by that branch alone, in its block.
   MCC_NOBRBOOL: off. */
static void br_bools(Func *fn)
{
    static int off = -1;
    u32 b, nuses, *uses;
    if (off < 0)
        off = getenv("MCC_NOBRBOOL") != 0;
    if (off)
        return;
    f = fn;
    uses = count_uses(&nuses);
    for (b = 1; b < f->nblk; b++) {
        Block *bb = &f->blk[b];
        u32 x, s, c[8], n = 0, k, t, acc, sw = 0;
        u64 z;
        Ins *i;
        if (bb->term != TERM_BR || !bb->arg)
            continue;
        x = ir_resolve(f, bb->arg);
        i = &f->ins[x];
        /* the branch is on "the chain is 0" (x = (s == 0)), or on the chain itself (then the two ways change places) */
        if (i->op == OP_EQ && i->ty == IT_I32 && x < nuses && uses[x] == 1 && i->blk == b && ir_is_const(f, ir_resolve(f, i->b), &z) && z == 0) {
            s = ir_resolve(f, i->a);
        } else {
            s = x;
            sw = 1;
        }
        t = s;
        while (n < 7) {
            Ins *si = &f->ins[t];
            if (si->op != OP_SELECT || si->ty != IT_I32 || t >= nuses || uses[t] != 1 || si->blk != b ||
                !ir_is_const(f, ir_resolve(f, si->b), &z) || z != 0)
                break;
            c[n++] = ir_resolve(f, si->a);
            t = ir_resolve(f, si->c);
        }
        if (!n)
            continue;
        /* the innermost: c1 == 0 (its test is c1), or any truth value (its test: that it is 0) */
        i = &f->ins[t];
        if (i->op == OP_EQ && i->ty == IT_I32 && t < nuses && uses[t] == 1 && i->blk == b && ir_is_const(f, ir_resolve(f, i->b), &z) && z == 0 &&
            f->ins[ir_resolve(f, i->a)].ty == IT_I32) {
            c[n++] = ir_resolve(f, i->a);
        } else if (ir_is_bool(f, t, 3) && f->ins[t].ty == IT_I32) {
            u32 e = ir_raw(f, OP_EQ, IT_I32, t, ir_const(f, IT_I32, 0));
            ir_append(f, b, e);
            c[n++] = e;
        } else {
            continue;
        }
        for (k = 0; k < n; k++)
            if (f->ins[c[k]].ty != IT_I32)
                break;
        if (k < n)
            continue;
        /* in the order the program made the tests: the innermost first */
        acc = c[n - 1];
        for (k = n - 1; k-- > 0;) {
            u32 o = ir_raw(f, OP_OR, IT_I32, acc, c[k]);
            ir_append(f, b, o);
            acc = o;
        }
        bb->arg = acc;
        if (sw) {
            /* (the chain itself was the condition: it holds when no test does) */
            u32 t0 = bb->succ[0];
            bb->succ[0] = bb->succ[1];
            bb->succ[1] = t0;
        }
    }
    free(uses);
    opt_dce(f);
}

/* ---- loop unswitching (x86-64 host) ----
   A branch inside a loop on a value the loop does not change goes the same way every trip. Where a loop has
   several such branches on one value (ufsm's write_spatial_ref and its kin: `ap ? ap->lut[c] : (c - mean) * isd`
   and `if (!hard)` at each of the eight corners of every voxel, the corner loops unrolled: a test, a branch and a
   jump each, 27 G of the 151 G there), the loop is made twice, the value is tested once before them, and each
   copy keeps the side that is its own. What the loop computes and something after it reads goes through a stack
   slot while there are two loops (opt_promote makes values of the slots again). The copies cost code: a loop of
   at most UNSW_LOOP instructions, UNSW_TOTAL new ones in a function, and only for two branches or more on the
   value (MCC_UNSWMIN) and one for every UNSW_PER instructions of the loop (MCC_UNSWPER: two branches in the 1900
   instructions of ufsm's vf_decode_sub made test_volcomp_fast 1 G slower). The value is one tested as it is (a
   pointer, a flag), not a comparison (MCC_UNSWCMP: those too; they are mostly the tests before inner loops, and
   test_spatial_augment was 1 to 2 G better without). Done before the vectoriser, on the function with its calls inlined. MCC_NOUNSWITCH: off;
   MCC_UNSWLOG: what was done. */
#define UNSW_LOOP 4000
#define UNSW_TOTAL 12000
#define UNSW_PER 300 /* instructions of loop for each branch that goes */

static int unsw_nocmp;
static int unsw_sel; /* choices (OP_SELECT) on the value count and go as branches do (MCC_NOUNSWSEL: not) */

/* the value a condition is about: x != 0 and x == 0 say what x says (*inv: the other way round) */
static u32 unsw_base(u32 c, int *inv)
{
    u64 z;
    *inv = 0;
    c = ir_resolve(f, c);
    while ((f->ins[c].op == OP_EQ || f->ins[c].op == OP_NE) && ir_is_const(f, f->ins[c].b, &z) && z == 0 &&
           (f->ins[ir_resolve(f, f->ins[c].a)].ty == IT_I32 || f->ins[ir_resolve(f, f->ins[c].a)].ty == IT_I64)) {
        *inv ^= f->ins[c].op == OP_EQ;
        c = ir_resolve(f, f->ins[c].a);
    }
    return c;
}

static int unsw_mem(int ty)
{
    return ty == IT_I32 ? M_32 : ty == IT_I64 ? M_64 : ty == IT_F32 ? M_F32 : ty == IT_F64 ? M_F64 : ty == IT_V128 ? M_V128 :
           ty == IT_V256 ? M_V256 : M_V512;
}

/* One loop unswitched on one value. Returns the number of instructions copied, 0 if nothing was done. */
static int unsw_cmp_u32(const void *a, const void *b)
{
    u32 x = *(const u32 *)a, y = *(const u32 *)b;
    return x < y ? -1 : x > y;
}

static u32 unswitch_one(u32 room, u32 minbr, u32 per, int *slots, u32 peel_h)
{
    u32 *mark, *stack, *vmap, *bmap, *lblk, nl, k, p, v, sp, n0, nb0, q;
    u32 best_h = 0, best_c = 0, best_n = 0, best_size = 0, h, c, pre, N, done = 0;
    compute_dom();
    nb0 = f->nblk;
    mark = (u32 *)xmalloc((size_t)nb0 * 4 * sizeof(u32));
    stack = mark + nb0;
    bmap = stack + nb0;
    lblk = bmap + nb0;
    /* the loop and the value: the most branches, of the innermost loops first. mark[b] == h says b is in h's loop
       (each head marks with its own number, so nothing is cleared between loops), and lblk lists the loop's blocks:
       what is done per loop is by the loop's size, not the function's (1300 loops in a function of 20000 blocks,
       a generated program, took 35 G instructions here, six rounds of it) */
    for (p = 0; p < nb0; p++)
        mark[p] = 0;
    for (k = peel_h ? 0 : nrpo; k-- > 0;) {
        u32 size = 0, cand[16], cnt[16], nc = 0, nout = 0;
        Block *hb;
        int ok = 1;
        h = rpo[k];
        hb = &f->blk[h];
        sp = 0;
        for (p = 0; p < hb->npreds; p++) {
            q = hb->preds[p];
            if (q < nb0 && rpo_num[q] != 0xffffffffU && dominates(h, q))
                stack[sp++] = q;
            else
                nout++;
        }
        if (getenv("MCC_UNSWLOG") && atoi(getenv("MCC_UNSWLOG")) > 2)
            fprintf(stderr, "  head b%lu: %lu back, %lu other\n", (unsigned long)h, (unsigned long)sp, (unsigned long)nout);
        if (!sp || nout != 1 || h == 1)
            continue;
        mark[h] = h;
        nl = 0;
        lblk[nl++] = h;
        while (sp) {
            u32 x = stack[--sp];
            if (mark[x] == h)
                continue;
            mark[x] = h;
            lblk[nl++] = x;
            for (p = 0; p < f->blk[x].npreds; p++) {
                q = f->blk[x].preds[p];
                if (mark[q] != h && sp < nb0)
                    stack[sp++] = q;
                else if (mark[q] != h)
                    ok = 0;
            }
        }
        if (ok && nl > 1)
            qsort(lblk, nl, sizeof(u32), unsw_cmp_u32); /* (in the order of their numbers, as the values are counted) */
        for (sp = 0; sp < nl && ok; sp++) {
            Block *bb;
            p = lblk[sp];
            bb = &f->blk[p];
            if (!p)
                continue;
            if (rpo_num[p] == 0xffffffffU || (bb->term != TERM_JMP && bb->term != TERM_BR)) {
                ok = 0;
                break;
            }
            for (v = bb->phis; v; v = f->ins[v].next)
                size++;
            for (v = bb->first; v && ok; v = f->ins[v].next) {
                Ins *i = &f->ins[v];
                size++;
                if ((i->op == OP_CALL && (i->flags & (IF_ALLOCA | IF_ASM))) ||
                    (ir_opcount_tab[i->op] == 255 && i->op != OP_CALL && i->op != OP_XI) || i->op == OP_COPY || i->op == OP_NOP)
                    ok = 0;
                if (i->op == OP_SELECT && unsw_sel) {
                    /* a choice on such a value (a branch that if-conversion took): both arms are computed every trip
                       and the choice is on the way of whatever it feeds; it counts as two branches */
                    int inv;
                    u64 z;
                    u32 sc = unsw_base(i->a, &inv);
                    if (!ir_is_const(f, sc, &z) && (f->ins[sc].ty == IT_I32 || f->ins[sc].ty == IT_I64) &&
                        defined_outside(sc, mark, h) && f->ins[sc].blk &&
                        !(unsw_nocmp && ((f->ins[sc].op >= OP_EQ && f->ins[sc].op <= OP_UGE) || (f->ins[sc].op >= OP_FEQ && f->ins[sc].op <= OP_FGE)))) {
                        for (q = 0; q < nc && cand[q] != sc; q++)
                            ;
                        if (q < nc)
                            cnt[q] += 2;
                        else if (nc < 16) {
                            cand[nc] = sc;
                            cnt[nc++] = 2;
                        }
                    }
                }
            }
            if (bb->term == TERM_BR && bb->succ[0] != bb->succ[1] && bb->arg) {
                int inv;
                u64 z;
                c = unsw_base(bb->arg, &inv);
                if (!ir_is_const(f, c, &z) && defined_outside(c, mark, h) && f->ins[c].blk &&
                    !(unsw_nocmp && ((f->ins[c].op >= OP_EQ && f->ins[c].op <= OP_UGE) || (f->ins[c].op >= OP_FEQ && f->ins[c].op <= OP_FGE)))) {
                    for (q = 0; q < nc && cand[q] != c; q++)
                        ;
                    if (q < nc)
                        cnt[q]++;
                    else if (nc < 16) {
                        cand[nc] = c;
                        cnt[nc++] = 1;
                    }
                }
            }
        }
        if (getenv("MCC_UNSWLOG") && atoi(getenv("MCC_UNSWLOG")) > 1)
            fprintf(stderr, "  %s loop b%lu: ok %d, %lu instructions, %lu values\n", f->name ? f->name : "?", (unsigned long)h, ok, (unsigned long)size, (unsigned long)nc);
        if (!ok || size > UNSW_LOOP || size > room)
            continue;
        for (q = 0; q < nc; q++)
            if (cnt[q] >= minbr && cnt[q] > best_n && size <= cnt[q] * per) {
                best_n = cnt[q];
                best_c = cand[q];
                best_h = h;
                best_size = size;
            }
    }
    if (peel_h)
        best_h = peel_h; /* (peel_loops: this loop, a copy of it run once in front of it) */
    if (!best_h) {
        free(mark);
        return 0;
    }
    h = best_h;
    c = best_c;
    /* the loop's blocks again */
    for (p = 0; p < nb0; p++)
        mark[p] = 0;
    sp = 0;
    pre = 0;
    for (p = 0; p < f->blk[h].npreds; p++) {
        q = f->blk[h].preds[p];
        if (rpo_num[q] != 0xffffffffU && dominates(h, q))
            stack[sp++] = q;
        else
            pre = q;
    }
    mark[h] = h;
    while (sp) {
        u32 x = stack[--sp];
        if (mark[x] == h)
            continue;
        mark[x] = h;
        for (p = 0; p < f->blk[x].npreds; p++)
            if (mark[f->blk[x].preds[p]] != h)
                stack[sp++] = f->blk[x].preds[p];
    }
    nl = 0;
    for (p = 1; p < nb0; p++)
        if (mark[p] == h)
            lblk[nl++] = p;
    n0 = f->nins;
    /* what the loop makes and something outside it reads (but a phi where the loop leaves, which gets the copy's
       value on the copy's edge): through a slot */
    {
        u32 *sl = (u32 *)xmalloc((size_t)n0 * sizeof(u32)), b, n, j;
        memset(sl, 0, (size_t)n0 * sizeof(u32));
#define UNSW_IN(x) ((x) < n0 && f->ins[x].blk && f->ins[x].blk < nb0 && mark[f->ins[x].blk] == h && \
                    f->ins[x].op != OP_CONST && f->ins[x].op != OP_FCONST && f->ins[x].op != OP_ADDR && f->ins[x].op != OP_SLOT)
#define UNSW_SLOT(x) \
    do { \
        if (!sl[x]) { \
            int ty_ = f->ins[x].ty; \
            u32 st_; \
            u32 sz_ = M_SIZE(unsw_mem(ty_)); \
            sl[x] = 1 + ir_new_slot(f, sz_, sz_); \
            st_ = ir_raw(f, OP_STORE, IT_VOID, ir_slot_addr(f, sl[x] - 1, 0), x); \
            f->ins[st_].mem = (u8)unsw_mem(ty_); \
            if (f->ins[x].op == OP_PHI) { \
                if (f->blk[f->ins[x].blk].first) \
                    ir_insert_before(f, f->blk[f->ins[x].blk].first, st_); \
                else \
                    ir_append(f, f->ins[x].blk, st_); \
            } else if (f->ins[x].next) \
                ir_insert_before(f, f->ins[x].next, st_); \
            else \
                ir_append(f, f->ins[x].blk, st_); \
            *slots = 1; \
        } \
    } while (0)
#define UNSW_LOAD(x, ld) \
    do { \
        int lty_ = f->ins[x].ty; /* (read before ir_slot_addr makes an instruction: one at a time) */ \
        u32 lad_ = ir_slot_addr(f, sl[x] - 1, 0); \
        (ld) = ir_raw(f, OP_LOAD, lty_, lad_, 0); \
        f->ins[ld].mem = (u8)unsw_mem(f->ins[x].ty); \
    } while (0)
        for (b = 1; b < nb0; b++) {
            u32 nx;
            if (mark[b] == h || f->blk[b].term == TERM_NONE)
                continue;
            for (v = f->blk[b].phis; v; v = f->ins[v].next)
                for (j = 0; j < f->ins[v].b; j++) {
                    u32 x = ir_resolve(f, f->xargs[f->ins[v].a + j]), ld, pb = f->blk[b].preds[j];
                    if (!UNSW_IN(x) || mark[pb] == h)
                        continue;
                    UNSW_SLOT(x);
                    UNSW_LOAD(x, ld);
                    ir_append(f, pb, ld);
                    f->xargs[f->ins[v].a + j] = ld;
                }
            for (v = f->blk[b].first; v; v = nx) {
                nx = f->ins[v].next;
                if (v >= n0)
                    continue; /* (a load just put in) */
                n = ir_opcount(f, v);
                for (j = 0; j < n; j++) {
                    u32 x = ir_resolve(f, *ir_opref(f, v, j)), ld;
                    if (!UNSW_IN(x))
                        continue;
                    UNSW_SLOT(x);
                    UNSW_LOAD(x, ld);
                    ir_insert_before(f, v, ld);
                    *ir_opref(f, v, j) = ld;
                }
                if (f->ins[v].op == OP_CALL) {
                    u32 x = ir_resolve(f, f->ins[v].c), ld;
                    if (UNSW_IN(x)) {
                        UNSW_SLOT(x);
                        UNSW_LOAD(x, ld);
                        ir_insert_before(f, v, ld);
                        f->ins[v].c = ld;
                    }
                }
            }
            if (f->blk[b].arg) {
                u32 x = ir_resolve(f, f->blk[b].arg), ld;
                if (UNSW_IN(x)) {
                    UNSW_SLOT(x);
                    UNSW_LOAD(x, ld);
                    ir_append(f, b, ld);
                    f->blk[b].arg = ld;
                }
            }
        }
        free(sl);
    }
    n0 = f->nins;
    vmap = (u32 *)xmalloc((size_t)n0 * sizeof(u32));
    memset(vmap, 0, (size_t)n0 * sizeof(u32));
#define UNSW_MAP(x) ((x) < n0 && vmap[x] ? vmap[x] : (x))
    /* the block between: where the value is tested */
    N = ir_new_block(f);
    f->blk[N].freq = f->blk[pre].freq < f->blk[h].freq || !f->blk[h].freq ? f->blk[pre].freq : f->blk[h].freq;
    ir_add_pred(f, N, pre);
    for (q = 0; q < 2; q++)
        if (f->blk[pre].succ[q] == h && (q == 0 || f->blk[pre].term == TERM_BR))
            f->blk[pre].succ[q] = N;
    for (p = 0; p < f->blk[h].npreds; p++)
        if (f->blk[h].preds[p] == pre)
            f->blk[h].preds[p] = N;
    for (k = 0; k < nb0; k++)
        bmap[k] = k;
    for (k = 0; k < nl; k++) {
        u32 nb = ir_new_block(f);
        bmap[lblk[k]] = nb;
        f->blk[nb].freq = f->blk[lblk[k]].freq;
        f->blk[nb].lhdr = f->blk[lblk[k]].lhdr;
        f->blk[nb].nounroll = f->blk[lblk[k]].nounroll;
    }
    for (k = 0; k < nl; k++) {
        u32 ob = lblk[k], nb = bmap[ob];
        for (p = 0; p < f->blk[ob].npreds; p++)
            ir_add_pred(f, nb, f->blk[ob].preds[p] < nb0 ? bmap[f->blk[ob].preds[p]] : f->blk[ob].preds[p]); /* (N is its own) */
        for (v = f->blk[ob].phis; v; v = f->ins[v].next) {
            u32 np = ir_phi(f, nb, f->ins[v].ty);
            f->ins[np].mem = f->ins[v].mem;
            f->ins[np].flags = f->ins[v].flags;
            f->ins[np].var = f->ins[v].var;
            vmap[v] = np;
            done++;
        }
        for (v = f->blk[ob].first; v; v = f->ins[v].next) {
            u32 nv;
            if (f->ins[v].op == OP_CALL) {
                u32 na = f->ins[v].b, *tmp = (u32 *)xmalloc((size_t)(na + 1) * sizeof(u32)), cur = f->cur;
                memcpy(tmp, f->xargs + f->ins[v].a, (size_t)na * sizeof(u32));
                f->cur = 0;
                nv = ir_call(f, f->ins[v].ty, f->ins[v].c, tmp, na, f->xargs[f->ins[v].a - 1], f->ins[v].flags);
                f->cur = cur;
                free(tmp);
            } else if (f->ins[v].op == OP_XI) {
                u32 na = f->ins[v].b, *tmp = (u32 *)xmalloc((size_t)(na + 1) * sizeof(u32)), cur = f->cur;
                memcpy(tmp, f->xargs + f->ins[v].a, (size_t)na * sizeof(u32));
                f->cur = 0;
                nv = ir_xi(f, f->ins[v].ty, f->ins[v].c, tmp, na);
                f->cur = cur;
                free(tmp);
            } else {
                nv = ir_raw(f, f->ins[v].op, f->ins[v].ty, f->ins[v].a, f->ins[v].b);
                f->ins[nv].c = f->ins[v].c;
            }
            f->ins[nv].mem = f->ins[v].mem;
            f->ins[nv].flags = f->ins[v].flags;
            f->ins[nv].loc = f->ins[v].loc;
            f->ins[nv].var = f->ins[v].var;
            ir_append(f, nb, nv);
            vmap[v] = nv;
            done++;
        }
    }
    for (k = 0; k < nl; k++) {
        u32 ob = lblk[k], nb = bmap[ob], n, j;
        for (v = f->blk[ob].phis; v; v = f->ins[v].next)
            for (j = 0; j < f->ins[v].b; j++) {
                u32 x = ir_resolve(f, f->xargs[f->ins[v].a + j]);
                f->xargs[f->ins[vmap[v]].a + j] = UNSW_MAP(x);
            }
        for (v = f->blk[nb].first; v; v = f->ins[v].next) {
            n = ir_opcount(f, v);
            for (j = 0; j < n; j++) {
                u32 x = ir_resolve(f, *ir_opref(f, v, j));
                *ir_opref(f, v, j) = UNSW_MAP(x);
            }
            if (f->ins[v].op == OP_CALL) {
                u32 x = ir_resolve(f, f->ins[v].c);
                f->ins[v].c = UNSW_MAP(x);
            }
        }
        f->blk[nb].term = f->blk[ob].term;
        if (f->blk[ob].arg) {
            u32 x = ir_resolve(f, f->blk[ob].arg);
            f->blk[nb].arg = UNSW_MAP(x);
        }
        n = nsuccs(&f->blk[ob]);
        for (j = 0; j < n; j++) {
            u32 s2 = f->blk[ob].succ[j];
            f->blk[nb].succ[j] = bmap[s2];
            if (mark[s2] != h && !(j == 1 && f->blk[ob].succ[0] == s2)) {
                /* a way out: the block there is come to from the copy too */
                u32 pi = pred_index(s2, ob);
                ir_add_pred(f, s2, nb);
                for (v = f->blk[s2].phis; v; v = f->ins[v].next) {
                    u32 x = ir_resolve(f, f->xargs[f->ins[v].a + pi]);
                    ir_phi_add_arg(f, v, UNSW_MAP(x));
                }
            }
        }
    }
    if (peel_h) {
        /* the copy is the first trip: come to from N alone, and its ways back go to the loop, which is come to from
           them alone (with the values the copy made where the loop's own next trip would have made them) */
        u32 hc = bmap[h], np0 = f->blk[h].npreds, j;
        f->blk[N].term = TERM_JMP;
        f->blk[N].arg = 0;
        f->blk[N].succ[0] = hc;
        f->blk[N].succ[1] = 0;
        for (p = 0; p < np0; p++) {
            u32 lc;
            q = f->blk[h].preds[p];
            if (q == N)
                continue;
            lc = bmap[q];
            for (j = 0; j < nsuccs(&f->blk[lc]); j++)
                if (f->blk[lc].succ[j] == hc)
                    f->blk[lc].succ[j] = h;
            ir_add_pred(f, h, lc);
            for (v = f->blk[h].phis; v; v = f->ins[v].next) {
                u32 x = ir_resolve(f, f->xargs[f->ins[v].a + p]);
                ir_phi_add_arg(f, v, UNSW_MAP(x));
            }
        }
        for (p = f->blk[hc].npreds; p-- > 0;)
            if (f->blk[hc].preds[p] != N)
                remove_pred(hc, p);
        remove_pred(h, pred_index(h, N));
        free(vmap);
        free(mark);
        return done ? done : 1;
    }
    /* the test, and each loop's own side of the branches */
    f->blk[N].term = TERM_BR;
    f->blk[N].arg = c;
    f->blk[N].succ[0] = h;
    f->blk[N].succ[1] = bmap[h];
    for (k = 0; k < nl; k++) {
        int copy;
        for (copy = 0; copy < 2; copy++) {
            u32 b = copy ? bmap[lblk[k]] : lblk[k], keep, drop;
            Block *bb = &f->blk[b];
            int inv;
            for (v = bb->first; v && unsw_sel; v = q) {
                q = f->ins[v].next;
                if (f->ins[v].op == OP_SELECT && unsw_base(f->ins[v].a, &inv) == c)
                    ir_replace(f, v, ((copy == 0) != (inv != 0)) ? f->ins[v].b : f->ins[v].c); /* this loop's arm */
            }
            if (bb->term != TERM_BR || bb->succ[0] == bb->succ[1] || !bb->arg || unsw_base(bb->arg, &inv) != c)
                continue;
            /* (the first loop runs where c is not 0) */
            keep = ((copy == 0) != (inv != 0)) ? 0 : 1;
            drop = bb->succ[!keep];
            keep = bb->succ[keep];
            bb->term = TERM_JMP;
            bb->arg = 0;
            bb->succ[0] = keep;
            bb->succ[1] = 0;
            remove_edge(b, drop);
        }
    }
    if (getenv("MCC_UNSWLOG"))
        fprintf(stderr, "unswitch %s: loop at b%lu, %lu instructions, %lu branches on v%lu\n", f->name ? f->name : "?",
                (unsigned long)h, (unsigned long)best_size, (unsigned long)best_n, (unsigned long)c);
    free(vmap);
    free(mark);
    return done ? done : 1;
}
#undef UNSW_IN
#undef UNSW_SLOT
#undef UNSW_LOAD
#undef UNSW_MAP

/* ---- value ranges (SPEC: static-work/SPEC.md, section 4) ----
   What is known of an integer value at a place: a signed and an unsigned range, low bits known to be 0, "a power
   of two or 0". Facts come from the assumptions (OP_ASSUME: [[assume(e)]], __builtin_assume, __builtin_unreachable,
   __builtin_assume_aligned), from the branch a block is come to by, and from what is registered from outside
   (opt_range_seed: device code's threadIdx and the like). A fact is about an SSA value, which never changes, so it
   holds wherever its source has been passed: in the blocks the source's block dominates, and after the assumption
   in its own block. The rest is worked out from the instruction that makes the value and its operands' ranges.

   One analysis for host and device: opt_range_begin(fn) reads the function as it stands (dominators, facts);
   opt_range / opt_range_at answer until the function is changed; opt_range_end() frees. range_apply (x86-64 host)
   is the consumer here; device consumers are the PTX back end's. MCC_NORANGE: no fact is read. */
typedef struct Range {
    i64 smin, smax;
    u64 umin, umax;
    u8 tz;    /* so many low bits are 0 */
    u8 pow2z; /* a power of two, or 0 */
} Range;

typedef struct RFact {
    u32 val, blk, after; /* holds in blk past the instruction of order `after` (0: all of it; RF_END: at its end only), and
                            below blk; RF_EDGE0 / 1: only on the way from blk's branch to its first / second successor
                            (what a phi there gets from blk: a loop's counter after the test at the loop's end) */
    u32 next, eq;        /* eq: the value is this other value (0: none) */
    Range r;
} RFact;

#define RF_END 0xffffffffU
#define RF_EDGE0 0xfffffffdU
#define RF_EDGE1 0xfffffffeU
#define RF_DEPTH 6
static RFact *rf;
static u32 nrf, caprf, *rf_head, *rf_ord, rf_n;
static struct RSeed { u32 val; Range r; } *rf_seed;
static u32 rf_nseed, rf_capseed;
static int rf_built;
int (*opt_range_hook)(Func *fn, u32 v, i64 *smin, i64 *smax, int *zero_low);
static u32 rf_lim; /* rf_learn inside a phi: only of values made above this block */
/* What is worked out of a value from its instruction alone - no fact of it or of anything it is made of, no phi (which
   reads its operands as they come in), not cut short by RF_DEPTH - is the same wherever it is asked: kept by value */
static Range *rf_cache;
static u8 *rf_cached;
static int rf_dep; /* range_of: the result so far hangs on the place or the depth */
static int rf_building; /* (not while the facts are still being read: the next one may be of this value) */

static Range r_full(int ty)
{
    Range r;
    if (ty == IT_I32) {
        r.smin = -(i64)0x7fffffffL - 1;
        r.smax = 0x7fffffffL;
        r.umin = 0;
        r.umax = 0xffffffffUL;
    } else {
        r.smin = (i64)((u64)1 << 63);
        r.smax = (i64)(~(u64)0 >> 1);
        r.umin = 0;
        r.umax = ~(u64)0;
    }
    r.tz = 0;
    r.pow2z = 0;
    return r;
}

/* the two ranges say the same thing where they can; returns 0 if nothing is left (a contradiction: not used) */
static int r_norm(Range *r, int ty)
{
    Range fl = r_full(ty);
    if (r->smin < fl.smin)
        r->smin = fl.smin;
    if (r->smax > fl.smax)
        r->smax = fl.smax;
    if (r->umax > fl.umax)
        r->umax = fl.umax;
    if (r->smin >= 0) {
        if ((u64)r->smin > r->umin)
            r->umin = (u64)r->smin;
        if ((u64)r->smax < r->umax)
            r->umax = (u64)r->smax;
    }
    if (r->umax <= (u64)fl.smax) {
        if ((i64)r->umin > r->smin)
            r->smin = (i64)r->umin;
        if ((i64)r->umax < r->smax)
            r->smax = (i64)r->umax;
    }
    return r->smin <= r->smax && r->umin <= r->umax;
}

static void r_meet(Range *r, const Range *o)
{
    if (o->smin > r->smin)
        r->smin = o->smin;
    if (o->smax < r->smax)
        r->smax = o->smax;
    if (o->umin > r->umin)
        r->umin = o->umin;
    if (o->umax < r->umax)
        r->umax = o->umax;
    if (o->tz > r->tz)
        r->tz = o->tz;
    r->pow2z |= o->pow2z;
}

static void r_join(Range *r, const Range *o)
{
    if (o->smin < r->smin)
        r->smin = o->smin;
    if (o->smax > r->smax)
        r->smax = o->smax;
    if (o->umin < r->umin)
        r->umin = o->umin;
    if (o->umax > r->umax)
        r->umax = o->umax;
    if (o->tz < r->tz)
        r->tz = o->tz;
    r->pow2z &= o->pow2z;
}

static int rf_valid(const RFact *q, u32 blk, u32 ord)
{
    if (q->blk == blk) {
        if (q->after == 0)
            return 1;
        if (q->after == RF_EDGE0 || q->after == RF_EDGE1)
            return ord == q->after;
        if (q->after == RF_END)
            return ord >= RF_EDGE0;
        return ord != 0 && ord > q->after;
    }
    if (q->after == RF_EDGE0 || q->after == RF_EDGE1)
        return 0;
    return rpo_num[blk] != 0xffffffffU && rpo_num[q->blk] != 0xffffffffU && dominates(q->blk, blk);
}

static u32 ctz64(u64 x)
{
    u32 n = 0;
    if (!x)
        return 63;
    while (!(x & 1))
        x >>= 1, n++;
    return n;
}

static int add_ok(i64 a, i64 b, i64 *o)
{
    if ((b > 0 && a > (i64)(~(u64)0 >> 1) - b) || (b < 0 && a < (i64)((u64)1 << 63) - b))
        return 0;
    *o = a + b;
    return 1;
}

static int mul_ok(i64 a, i64 b, i64 *o)
{
    const i64 mx = (i64)(~(u64)0 >> 1), mn = (i64)((u64)1 << 63);
    if (a == 0 || b == 0) {
        *o = 0;
        return 1;
    }
    if ((a == -1 && b == mn) || (b == -1 && a == mn))
        return 0;
    if (a > 0 ? (b > 0 ? a > mx / b : b < mn / a) : (b > 0 ? a < mn / b : a < mx / b))
        return 0;
    *o = a * b;
    return 1;
}

static Range range_of(u32 v, u32 blk, u32 ord, int depth);
static Range range_of1(u32 v, u32 blk, u32 ord, int depth)
{
    Ins *i;
    Range r, a, b;
    int ty, nowrap;
    u64 c;
    u32 k;
    v = ir_resolve(f, v);
    i = &f->ins[v];
    ty = i->ty;
    if (ty != IT_I32 && ty != IT_I64)
        return r_full(IT_I64);
    r = r_full(ty);
    if (ir_is_const(f, v, &c)) {
        r.smin = r.smax = ty == IT_I32 ? (i64)(i32)(u32)c : (i64)c;
        r.umin = r.umax = ty == IT_I32 ? (u32)c : c;
        r.tz = (u8)ctz64(c);
        r.pow2z = !(c & (c - 1));
        return r;
    }
    if (depth >= RF_DEPTH || i->op == OP_PHI)
        rf_dep = 1;
    nowrap = ty == IT_I32 && (i->op == OP_ADD || i->op == OP_SUB || i->op == OP_MUL || i->op == OP_SHL) &&
             (i->flags & (opt_dev_fn ? IF_NSWD : IF_NSW)) != 0;
    if (depth < RF_DEPTH && i->blk)
        switch (i->op) {
        case OP_ZEXT8: r.smin = 0, r.smax = 255; break;
        case OP_ZEXT16: r.smin = 0, r.smax = 65535; break;
        case OP_SEXT8: r.smin = -128, r.smax = 127; break;
        case OP_SEXT16: r.smin = -32768, r.smax = 32767; break;
        case OP_LOAD:
            if (opt_range_hook) {
                /* (a class of loads known from outside: device code's threadIdx, blockIdx, blockDim, gridDim) */
                i64 lo = r.smin, hi = r.smax;
                int z = 0;
                if (opt_range_hook(f, v, &lo, &hi, &z)) {
                    if (lo > r.smin)
                        r.smin = lo;
                    if (hi < r.smax)
                        r.smax = hi;
                    r.tz = (u8)(z < 0 ? 0 : z > 63 ? 63 : z);
                    break;
                }
            }
            if (i->mem == M_8U)
                r.smin = 0, r.smax = 255;
            else if (i->mem == M_16U)
                r.smin = 0, r.smax = 65535;
            else if (i->mem == M_8S)
                r.smin = -128, r.smax = 127;
            else if (i->mem == M_16S)
                r.smin = -32768, r.smax = 32767;
            break;
        case OP_EQ: case OP_NE: case OP_SLT: case OP_SLE: case OP_SGT: case OP_SGE: case OP_ULT: case OP_ULE: case OP_UGT: case OP_UGE: {
            int oty = f->ins[ir_resolve(f, i->a)].ty, res = -1;
            r.smin = 0, r.smax = 1;
            if (oty != IT_I32 && oty != IT_I64)
                break;
            if (ir_resolve(f, i->a) == ir_resolve(f, i->b)) {
                r.smin = r.smax = i->op == OP_EQ || i->op == OP_SLE || i->op == OP_SGE || i->op == OP_ULE || i->op == OP_UGE;
                break;
            }
            a = range_of(i->a, blk, ord, depth + 1);
            b = range_of(i->b, blk, ord, depth + 1);
            switch (i->op) {
            case OP_EQ: case OP_NE: {
                int ne = a.smax < b.smin || b.smax < a.smin || a.umax < b.umin || b.umax < a.umin ||
                         (a.tz && b.tz == 0 && b.smin == b.smax && (b.smin & (((i64)1 << (a.tz > 62 ? 62 : a.tz)) - 1)));
                int eq = a.smin == a.smax && b.smin == b.smax && a.smin == b.smin;
                res = ne ? i->op == OP_NE : eq ? i->op == OP_EQ : -1;
                break;
            }
            case OP_SLT: res = a.smax < b.smin ? 1 : a.smin >= b.smax ? 0 : -1; break;
            case OP_SLE: res = a.smax <= b.smin ? 1 : a.smin > b.smax ? 0 : -1; break;
            case OP_SGT: res = a.smin > b.smax ? 1 : a.smax <= b.smin ? 0 : -1; break;
            case OP_SGE: res = a.smin >= b.smax ? 1 : a.smax < b.smin ? 0 : -1; break;
            case OP_ULT: res = a.umax < b.umin ? 1 : a.umin >= b.umax ? 0 : -1; break;
            case OP_ULE: res = a.umax <= b.umin ? 1 : a.umin > b.umax ? 0 : -1; break;
            case OP_UGT: res = a.umin > b.umax ? 1 : a.umax <= b.umin ? 0 : -1; break;
            default: res = a.umin >= b.umax ? 1 : a.umax < b.umin ? 0 : -1; break;
            }
            if (res >= 0)
                r.smin = r.smax = res;
            break;
        }
        case OP_ZEXT32:
            a = range_of(i->a, blk, ord, depth + 1);
            r.smin = (i64)a.umin, r.smax = (i64)a.umax;
            r.tz = a.tz;
            r.pow2z = a.pow2z;
            break;
        case OP_SEXT32:
            a = range_of(i->a, blk, ord, depth + 1);
            r.smin = a.smin, r.smax = a.smax;
            r.tz = a.tz;
            r.pow2z = a.pow2z && a.smin >= 0;
            break;
        case OP_TRUNC:
            a = range_of(i->a, blk, ord, depth + 1);
            if (a.smin >= r.smin && a.smax <= r.smax)
                r.smin = a.smin, r.smax = a.smax;
            else if (a.umax <= 0xffffffffUL)
                r.umin = a.umin, r.umax = a.umax;
            r.tz = a.tz > 32 ? 32 : a.tz;
            break;
        case OP_AND:
            a = range_of(i->a, blk, ord, depth + 1);
            b = range_of(i->b, blk, ord, depth + 1);
            if (a.smin >= 0 || b.smin >= 0) {
                r.smin = 0;
                r.smax = a.smin >= 0 && b.smin >= 0 ? (a.smax < b.smax ? a.smax : b.smax) : a.smin >= 0 ? a.smax : b.smax;
            }
            r.tz = a.tz > b.tz ? a.tz : b.tz;
            /* (every bit one of them may have is a bit the other is known not to have) */
            if ((b.smin >= 0 && a.tz < 63 && ((u64)b.smax >> a.tz) == 0) || (a.smin >= 0 && b.tz < 63 && ((u64)a.smax >> b.tz) == 0))
                r.smin = r.smax = 0;
            break;
        case OP_OR: case OP_XOR:
            a = range_of(i->a, blk, ord, depth + 1);
            b = range_of(i->b, blk, ord, depth + 1);
            if (a.smin >= 0 && b.smin >= 0) {
                u64 m = (u64)(a.smax > b.smax ? a.smax : b.smax), p = 1;
                while (p <= m && p)
                    p <<= 1;
                r.smin = 0;
                if (p)
                    r.smax = (i64)(p - 1);
            }
            r.tz = a.tz < b.tz ? a.tz : b.tz;
            break;
        case OP_SHL:
            a = range_of(i->a, blk, ord, depth + 1);
            if (ir_is_const(f, ir_resolve(f, i->b), &c) && c < 62) {
                i64 lo, hi;
                if (mul_ok(a.smin, (i64)1 << c, &lo) && mul_ok(a.smax, (i64)1 << c, &hi) &&
                    (ty == IT_I64 || nowrap || (lo >= r.smin && hi <= r.smax))) {
                    if (lo > r.smin && lo <= r.smax)
                        r.smin = lo;
                    if (hi < r.smax && hi >= r.smin)
                        r.smax = hi;
                }
                r.tz = (u8)(a.tz + c > 63 ? 63 : a.tz + c);
            }
            break;
        case OP_SHR:
            a = range_of(i->a, blk, ord, depth + 1);
            if (ir_is_const(f, ir_resolve(f, i->b), &c) && c < 64) {
                r.umin = a.umin >> c, r.umax = a.umax >> c;
                if (c)
                    r.smin = 0, r.smax = (i64)r.umax;
            }
            break;
        case OP_SAR:
            a = range_of(i->a, blk, ord, depth + 1);
            if (ir_is_const(f, ir_resolve(f, i->b), &c) && c < 64)
                r.smin = a.smin >> c, r.smax = a.smax >> c; /* (an arithmetic shift, as every compiler mcc is built by has it) */
            break;
        case OP_ADD: case OP_SUB: case OP_MUL: {
            i64 lo = 0, hi = 0, t[4];
            int ok;
            a = range_of(i->a, blk, ord, depth + 1);
            b = range_of(i->b, blk, ord, depth + 1);
            if (i->op == OP_ADD)
                ok = add_ok(a.smin, b.smin, &lo) && add_ok(a.smax, b.smax, &hi);
            else if (i->op == OP_SUB)
                ok = b.smax != (i64)((u64)1 << 63) && b.smin != (i64)((u64)1 << 63) && add_ok(a.smin, -b.smax, &lo) &&
                     add_ok(a.smax, -b.smin, &hi);
            else {
                ok = mul_ok(a.smin, b.smin, &t[0]) && mul_ok(a.smin, b.smax, &t[1]) && mul_ok(a.smax, b.smin, &t[2]) &&
                     mul_ok(a.smax, b.smax, &t[3]);
                if (ok) {
                    lo = hi = t[0];
                    for (k = 1; k < 4; k++) {
                        if (t[k] < lo)
                            lo = t[k];
                        if (t[k] > hi)
                            hi = t[k];
                    }
                }
            }
            /* (in 32 bits: the sum as a number, which is the value where it fits, or where the program's own
               arithmetic stood there, IF_NSW: then it did not wrap. In 64 bits a sum that leaves the range is
               not known) */
            if (ok && (ty == IT_I64 || (lo >= r.smin && hi <= r.smax) || nowrap)) {
                if (ty == IT_I32 && !(lo >= r.smin && hi <= r.smax)) {
                    if (lo > r.smin && lo <= r.smax)
                        r.smin = lo;
                    if (hi < r.smax && hi >= r.smin)
                        r.smax = hi;
                } else {
                    r.smin = lo, r.smax = hi;
                }
            }
            if (i->op == OP_MUL)
                r.tz = (u8)(a.tz + b.tz > 63 ? 63 : a.tz + b.tz);
            else
                r.tz = a.tz < b.tz ? a.tz : b.tz;
            break;
        }
        case OP_UDIV: case OP_UREM: case OP_SDIV: case OP_SREM:
            a = range_of(i->a, blk, ord, depth + 1);
            b = range_of(i->b, blk, ord, depth + 1);
            if (i->op == OP_UDIV && b.umin > 0)
                r.umin = a.umin / b.umax, r.umax = a.umax / b.umin;
            else if (i->op == OP_UREM && b.umax > 0)
                r.umin = 0, r.umax = a.umax < b.umax - 1 ? a.umax : b.umax - 1;
            else if (i->op == OP_SDIV && a.smin >= 0 && b.smin > 0)
                r.smin = a.smin / b.smax, r.smax = a.smax / b.smin;
            else if (i->op == OP_SREM && b.smin > 0) {
                r.smax = b.smax - 1;
                r.smin = a.smin >= 0 ? 0 : -(b.smax - 1);
                if (a.smin >= 0 && a.smax < r.smax)
                    r.smax = a.smax;
            }
            break;
        case OP_SELECT:
            a = range_of(i->b, blk, ord, depth + 1);
            b = range_of(i->c, blk, ord, depth + 1);
            r = a;
            r_join(&r, &b);
            break;
        case OP_CLZ: case OP_CTZ: case OP_POPCNT:
            r.smin = 0, r.smax = ty == IT_I32 ? 32 : 64;
            break;
        case OP_PHI: {
            Block *pb = &f->blk[i->blk];
            u32 n = i->b, j, self = 0, other = 0;
            Range cr = r;
            if (n == 2 && pb->npreds == 2) {
                /* a counter: from its first value by a constant step that does not wrap, it never passes back over it */
                for (j = 0; j < 2 && !self; j++) {
                    u32 x = ir_resolve(f, f->xargs[i->a + j]);
                    Ins *xi = &f->ins[x];
                    if (xi->op == OP_ADD && xi->blk && (xi->ty == IT_I64 || (xi->flags & (opt_dev_fn ? IF_NSWD : IF_NSW))) &&
                        ((ir_resolve(f, xi->a) == v && ir_is_const(f, ir_resolve(f, xi->b), &c)) ||
                         (ir_resolve(f, xi->b) == v && ir_is_const(f, ir_resolve(f, xi->a), &c))) && c)
                        self = j + 1, other = 1 - j;
                }
                if (self && rpo_num[pb->preds[other]] != 0xffffffffU) {
                    i64 st = ty == IT_I32 ? (i64)(i32)(u32)c : (i64)c;
                    a = range_of(f->xargs[i->a + other], pb->preds[other], RF_END, depth + 1);
                    /* (in 64 bits nothing says the sum does not wrap: only small steps from a first value far from
                       the ends, where wrapping would take 2^50 trips; a hash stepped by a large constant is no counter) */
                    if (ty == IT_I64 && (st > 4096 || st < -4096 || a.smin < -((i64)1 << 62) || a.smax > ((i64)1 << 62)))
                        ;
                    else if (st > 0)
                        cr.smin = a.smin;
                    else
                        cr.smax = a.smax;
                }
            }
            /* and what comes in each way, as it is known on that way (past the test at a loop's end) */
            if (n >= 1 && n <= 4 && n == pb->npreds) {
                a = r;
                for (j = 0; j < n; j++) {
                    u32 p = pb->preds[j];
                    const Block *qb = &f->blk[p];
                    if (rpo_num[p] == 0xffffffffU)
                        break;
                    b = range_of(f->xargs[i->a + j], p,
                                 qb->term == TERM_BR && qb->succ[0] != qb->succ[1] ? (qb->succ[0] == i->blk ? RF_EDGE0 : RF_EDGE1) : RF_END,
                                 depth + 2);
                    if (!j)
                        a = b;
                    else
                        r_join(&a, &b);
                }
                if (j == n)
                    r = a;
            }
            r_meet(&r, &cr);
            break;
        }
        }
    if (!r_norm(&r, ty))
        r = r_full(ty);
    for (k = 0; k < rf_nseed; k++)
        if (rf_seed[k].val == v)
            r_meet(&r, &rf_seed[k].r), rf_dep = 1;
    if (v < rf_n) {
        if (rf_head[v])
            rf_dep = 1;
        for (k = rf_head[v]; k; k = rf[k].next)
            if (rf_valid(&rf[k], blk, ord))
                r_meet(&r, &rf[k].r);
    }
    if (!r_norm(&r, ty))
        r = r_full(ty); /* (two facts that cannot both hold: the place is not reached; nothing is made of it) */
    return r;
}

static Range range_of(u32 v, u32 blk, u32 ord, int depth)
{
    Range r;
    int dep0 = rf_dep;
    v = ir_resolve(f, v);
    if (v < rf_n && rf_cached[v])
        return rf_cache[v];
    rf_dep = 0;
    r = range_of1(v, blk, ord, depth);
    if (!rf_dep && v < rf_n && !rf_building) {
        rf_cache[v] = r;
        rf_cached[v] = 1;
    }
    rf_dep |= dep0;
    return r;
}

static void rf_add(u32 val, u32 blk, u32 after, const Range *r, u32 eq)
{
    RFact *q;
    val = ir_resolve(f, val);
    if (val >= rf_n || f->ins[val].op == OP_CONST || (f->ins[val].ty != IT_I32 && f->ins[val].ty != IT_I64))
        return;
    /* only of a value made above the source: one made below it and read back round a loop (through a phi the
       assumption looked into) is another value by the time it is read under the source again */
    if (!f->ins[val].blk || rpo_num[f->ins[val].blk] == 0xffffffffU || !dominates(f->ins[val].blk, blk))
        return;
    if (eq && (eq >= rf_n || !f->ins[eq].blk || rpo_num[f->ins[eq].blk] == 0xffffffffU || !dominates(f->ins[eq].blk, blk)))
        return;
    if (rf_lim && (f->ins[val].blk == rf_lim || !dominates(f->ins[val].blk, rf_lim) ||
                   (eq && (f->ins[eq].blk == rf_lim || !dominates(f->ins[eq].blk, rf_lim)))))
        return; /* (above the phi's block, not in it) */
    /* (one value in another's place only for numbers: a pointer equal to another is still not a way to reach
       what the other was made from, as the alias tests read it) */
    if (eq && f->ins[val].ty != IT_I32)
        return;
    if (nrf == caprf) {
        caprf = caprf ? caprf * 2 : 64;
        rf = (RFact *)xrealloc(rf, caprf * sizeof(RFact));
    }
    q = &rf[nrf];
    q->val = val;
    q->blk = blk;
    q->after = after;
    q->r = *r;
    q->eq = eq;
    q->next = rf_head[val];
    rf_head[val] = nrf++;
}

/* c is true (truth) or false at the source (blk, after): what that says of the values it is made of */
static void rf_learn(u32 c, int truth, u32 blk, u32 after, int depth)
{
    Ins *i;
    u64 k;
    int op, ty;
    u32 x, y;
    Range r;
    c = ir_resolve(f, c);
    i = &f->ins[c];
    if (depth > 8 || ir_is_const(f, c, &k))
        return;
    op = i->op;
    if (i->ty == IT_I32 || i->ty == IT_I64) {
        /* the value itself: 0, or not 0 */
        r = r_full(i->ty);
        if (truth)
            r.umin = 1;
        else
            r.smin = r.smax = 0, r.umax = 0;
        if (truth && op >= OP_EQ && op <= OP_UGE)
            r.smin = r.smax = 1, r.umax = 1;
        rf_add(c, blk, after, &r, 0);
    }
    if (op == OP_AND && i->ty == IT_I32 && ir_is_bool(f, ir_resolve(f, i->a), 3) && ir_is_bool(f, ir_resolve(f, i->b), 3)) {
        if (truth) {
            rf_learn(i->a, 1, blk, after, depth + 1);
            rf_learn(i->b, 1, blk, after, depth + 1);
        }
        return;
    }
    if (op == OP_OR && i->ty == IT_I32) {
        if (!truth) {
            rf_learn(i->a, 0, blk, after, depth + 1);
            rf_learn(i->b, 0, blk, after, depth + 1);
        }
        return;
    }
    if (op == OP_SELECT) {
        u64 kb = 1, kc = 1;
        int cb = ir_is_const(f, ir_resolve(f, i->b), &kb), cc = ir_is_const(f, ir_resolve(f, i->c), &kc);
        if (truth && cc && !kc) {
            rf_learn(i->a, 1, blk, after, depth + 1);
            rf_learn(i->b, 1, blk, after, depth + 1);
        } else if (truth && cb && !kb) {
            rf_learn(i->a, 0, blk, after, depth + 1);
            rf_learn(i->c, 1, blk, after, depth + 1);
        } else if (!truth && cb && kb) {
            rf_learn(i->a, 0, blk, after, depth + 1);
            rf_learn(i->c, 0, blk, after, depth + 1);
        } else if (!truth && cc && kc) {
            rf_learn(i->a, 1, blk, after, depth + 1);
            rf_learn(i->b, 0, blk, after, depth + 1);
        }
        return;
    }
    if (op == OP_PHI) {
        /* `a && b` as the parser leaves it: 0 from where a failed, b's truth from where it was tested. True: that
           way was taken, so b holds and so does every test on the way to it */
        /* The phi was made when its block last ran, and what was tested on the way there was tested before that: of
           a value made above the phi's block (rf_lim) that still holds at the source, which the phi's block
           dominates; a value made below it (in a loop the phi heads) is another one by now */
        Block *pb = &f->blk[i->blk];
        u32 j, n = 0, w = 0, p = 0, lim0 = rf_lim;
        if (i->b != pb->npreds || rpo_num[i->blk] == 0xffffffffU || !dominates(i->blk, rf_lim ? rf_lim : blk))
            return;
        for (j = 0; j < i->b; j++) {
            u32 a = ir_resolve(f, f->xargs[i->a + j]);
            if (ir_is_const(f, a, &k) && (k != 0) != (truth != 0))
                continue;
            n++;
            w = a;
            p = pb->preds[j];
        }
        if (n != 1 || rpo_num[p] == 0xffffffffU)
            return;
        rf_lim = i->blk;
        /* (the tests on the way first: what the last one says of two values is read with their bounds known) */
        for (j = 0; j < 16 && p != 1 && !dominates(p, blk); j++) {
            Block *xb = &f->blk[p];
            if (xb->npreds == 1) {
                Block *qb = &f->blk[xb->preds[0]];
                if (qb->term == TERM_BR && qb->succ[0] != qb->succ[1] && qb->arg)
                    rf_learn(qb->arg, qb->succ[0] == p, blk, after, depth + 2);
            }
            if (idom[p] == p)
                break;
            p = idom[p];
        }
        rf_learn(w, truth, blk, after, depth + 1);
        rf_lim = lim0;
        return;
    }
    if (op < OP_EQ || op > OP_UGE)
        return;
    x = ir_resolve(f, i->a);
    y = ir_resolve(f, i->b);
    ty = f->ins[x].ty;
    if (ty != IT_I32 && ty != IT_I64)
        return;
    if (!truth) {
        static const u8 neg[10] = { OP_NE, OP_EQ, OP_SGE, OP_SGT, OP_SLE, OP_SLT, OP_UGE, OP_UGT, OP_ULE, OP_ULT };
        op = neg[op - OP_EQ];
    }
    if (ir_is_const(f, x, &k) && !ir_is_const(f, y, &k)) {
        static const u8 sw[10] = { OP_EQ, OP_NE, OP_SGT, OP_SGE, OP_SLT, OP_SLE, OP_UGT, OP_UGE, OP_ULT, OP_ULE };
        u32 t = x;
        x = y;
        y = t;
        op = sw[op - OP_EQ];
    }
    if (ir_is_const(f, y, &k)) {
        i64 sk = ty == IT_I32 ? (i64)(i32)(u32)k : (i64)k;
        u64 uk = ty == IT_I32 ? (u32)k : k;
        Range fl = r_full(ty);
        Ins *xi = &f->ins[x];
        r = fl;
        if (!k && (op == OP_EQ || op == OP_NE) && depth < 8 &&
            (xi->op == OP_PHI || xi->op == OP_SELECT || xi->op == OP_AND || xi->op == OP_OR || (xi->op >= OP_EQ && xi->op <= OP_UGE)))
            rf_learn(x, op == OP_NE, blk, after, depth + 1); /* (a truth value tested against 0) */
        if ((op == OP_ULT || op == OP_ULE) && xi->op == OP_ADD && xi->blk) {
            /* x + C <= K unsigned: the range test the folder makes of "x >= lo && x <= hi": x in [-C, K - C] */
            u64 ac;
            u32 w = ir_resolve(f, xi->a);
            if (ir_is_const(f, ir_resolve(f, xi->b), &ac) && !(op == OP_ULT && !uk)) {
                i64 lo = (i64)(0 - (u64)(ty == IT_I32 ? (i64)(i32)(u32)ac : (i64)ac)), hi;
                u64 span = uk - (u64)(op == OP_ULT);
                if (span <= (u64)fl.smax && lo > fl.smin && add_ok(lo, (i64)span, &hi) && hi <= fl.smax) {
                    Range z = fl;
                    z.smin = lo;
                    z.smax = hi;
                    rf_add(w, blk, after, &z, 0);
                }
            }
        }
        switch (op) {
        case OP_EQ:
            r.smin = r.smax = sk, r.umin = r.umax = uk;
            if (!k) {
                /* x & M == 0: low bits; x & (x - 1) == 0: a power of two or 0; x % 2^n == 0 */
                u64 m;
                Range z = fl;
                int two = xi->blk && (xi->op == OP_AND || xi->op == OP_UREM || xi->op == OP_SREM); /* (a and b are values) */
                u32 xa = two ? ir_resolve(f, xi->a) : 0, xb = two ? ir_resolve(f, xi->b) : 0;
                if (xi->op == OP_AND && (ir_is_const(f, xb, &m) || ir_is_const(f, xa, &m))) {
                    u32 o = ir_is_const(f, xb, &m) ? xa : xb;
                    z.tz = (u8)ctz64(~m);
                    if (z.tz)
                        rf_add(o, blk, after, &z, 0);
                } else if (xi->op == OP_AND) {
                    u32 o;
                    int s;
                    for (s = 0; s < 2; s++) {
                        Ins *d = &f->ins[s ? xa : xb];
                        o = s ? xb : xa;
                        if ((d->op == OP_ADD && ir_resolve(f, d->a) == o && ir_is_const(f, ir_resolve(f, d->b), &m) &&
                             (ty == IT_I32 ? (u32)m == 0xffffffffUL : m == ~(u64)0)) ||
                            (d->op == OP_SUB && ir_resolve(f, d->a) == o && ir_is_const(f, ir_resolve(f, d->b), &m) && m == 1)) {
                            z.pow2z = 1;
                            rf_add(o, blk, after, &z, 0);
                            break;
                        }
                    }
                } else if ((xi->op == OP_UREM || xi->op == OP_SREM) && ir_is_const(f, xb, &m) && m && !(m & (m - 1))) {
                    z.tz = (u8)ctz64(m);
                    rf_add(xa, blk, after, &z, 0);
                }
            }
            break;
        case OP_NE:
            if (!k)
                r.umin = 1;
            else if (sk == fl.smin)
                r.smin = sk + 1;
            else if (sk == fl.smax)
                r.smax = sk - 1;
            else
                return;
            break;
        case OP_SLT: if (sk == fl.smin) return; r.smax = sk - 1; break;
        case OP_SLE: r.smax = sk; break;
        case OP_SGT: if (sk == fl.smax) return; r.smin = sk + 1; break;
        case OP_SGE: r.smin = sk; break;
        case OP_ULT: if (!uk) return; r.umax = uk - 1; break;
        case OP_ULE: r.umax = uk; break;
        case OP_UGT: if (uk == fl.umax) return; r.umin = uk + 1; break;
        default: r.umin = uk; break;
        }
        rf_add(x, blk, after, &r, 0);
        return;
    }
    if (op == OP_EQ) {
        /* the later of the two is the earlier one (which is there wherever the later is) */
        r = r_full(ty);
        if (f->ins[x].op == OP_PARAM || (f->ins[y].op != OP_PARAM && x < y))
            rf_add(y, blk, after, &r, x);
        else
            rf_add(x, blk, after, &r, y);
        return;
    }
    if (op >= OP_SLT) {
        /* x < y, x <= y and the like between two values: each bounds the other by what is known of it here */
        int uns = op >= OP_ULT, o = uns ? op - (OP_ULT - OP_SLT) : op, strict = o == OP_SLT || o == OP_SGT;
        Range a, b, fa = r_full(ty), fb = r_full(ty);
        u32 lo = x, hi = y; /* lo < hi or lo <= hi */
        if (o == OP_SGT || o == OP_SGE)
            lo = y, hi = x;
        /* (as of just past the source: what the same assumption said before this is counted) */
        a = range_of(lo, blk, after == 0 || after >= RF_EDGE0 ? after : after + 1, 2);
        b = range_of(hi, blk, after == 0 || after >= RF_EDGE0 ? after : after + 1, 2);
        if (uns) {
            if (!(strict && b.umax == 0))
                fa.umax = b.umax - (u64)strict;
            if (!(strict && a.umin == r_full(ty).umax))
                fb.umin = a.umin + (u64)strict;
        } else {
            if (!(strict && b.smax == r_full(ty).smin))
                fa.smax = b.smax - strict;
            if (!(strict && a.smin == r_full(ty).smax))
                fb.smin = a.smin + strict;
        }
        rf_add(lo, blk, after, &fa, 0);
        rf_add(hi, blk, after, &fb, 0);
    }
}

static void range_free(void)
{
    free(rf);
    free(rf_head);
    free(rf_cache);
    free(rf_cached);
    rf_cache = 0;
    rf_cached = 0;
    rf = 0;
    rf_head = rf_ord = 0;
    nrf = caprf = rf_n = 0;
    rf_built = 0;
}

/* the facts of the function as it stands (f); compute_dom's tables are read until range_free */
static void range_build_x(int dom)
{
    static int off = -1;
    u32 k, b, v, ord;
    if (off < 0)
        off = getenv("MCC_NORANGE") != 0;
    range_free();
    rf_lim = 0;
    if (dom)
        compute_dom();
    rf_n = f->nins;
    rf_head = (u32 *)xmalloc((size_t)rf_n * 2 * sizeof(u32));
    rf_ord = rf_head + rf_n;
    memset(rf_head, 0, (size_t)rf_n * 2 * sizeof(u32));
    rf_cache = (Range *)xmalloc(((size_t)rf_n + 1) * sizeof(Range));
    rf_cached = (u8 *)xmalloc((size_t)rf_n + 1);
    memset(rf_cached, 0, (size_t)rf_n + 1);
    caprf = 64;
    rf = (RFact *)xmalloc(caprf * sizeof(RFact));
    nrf = 1; /* (0: the end of a list) */
    rf_built = 1;
    for (b = 1; b < f->nblk; b++)
        for (v = f->blk[b].first, ord = 1; v; v = f->ins[v].next)
            rf_ord[v] = ord++;
    if (off)
        return;
    rf_building = 1;
    for (k = 0; k < nrpo; k++) {
        Block *bb;
        b = rpo[k];
        bb = &f->blk[b];
        /* the branch this block is come to by */
        if (bb->npreds == 1 && b != 1) {
            Block *pb = &f->blk[bb->preds[0]];
            if (pb->term == TERM_BR && pb->succ[0] != pb->succ[1] && pb->arg)
                rf_learn(pb->arg, pb->succ[0] == b, b, 0, 0);
        }
        /* ... and the ways its own branch leaves by, where the block there has other ways in */
        if (bb->term == TERM_BR && bb->succ[0] != bb->succ[1] && bb->arg) {
            if (f->blk[bb->succ[0]].npreds != 1 && f->blk[bb->succ[0]].phis)
                rf_learn(bb->arg, 1, b, RF_EDGE0, 0);
            if (f->blk[bb->succ[1]].npreds != 1 && f->blk[bb->succ[1]].phis)
                rf_learn(bb->arg, 0, b, RF_EDGE1, 0);
        }
        for (v = bb->first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            u64 c;
            if (i->op != OP_ASSUME)
                continue;
            if (ir_is_const(f, ir_resolve(f, i->a), &c)) {
                /* never reached (__builtin_unreachable, or what an assumption folded to): where this is the first
                   thing in a block come to by a branch, the branch does not go this way */
                u32 w;
                int first = 1;
                if (c)
                    continue;
                for (w = bb->first; w != v && first; w = f->ins[w].next)
                    first = f->ins[w].op != OP_CALL && f->ins[w].op != OP_STORE && f->ins[w].op != OP_XI;
                if (first && bb->npreds == 1 && b != 1) {
                    u32 p = bb->preds[0];
                    Block *pb = &f->blk[p];
                    if (pb->term == TERM_BR && pb->succ[0] != pb->succ[1] && pb->arg)
                        rf_learn(pb->arg, pb->succ[0] != b, p, RF_END, 0);
                }
                continue;
            }
            rf_learn(i->a, 1, b, rf_ord[v], 0);
        }
    }
    rf_building = 0;
}

static void range_build(void)
{
    range_build_x(1);
}

/* gvn (SPEC section 5, no-alias by offset): accesses of sa bytes at a and sb bytes at b, where the store being
   looked at stands (rg_at). 1: the two addresses are one value plus offsets whose ranges there do not meet: a
   constant, or a constant and an index that is bounded by what is assumed ("y = arena + 4096; x = arena;
   y[0] = 1" leaves x[i] known under assume(i < 4096)). The ranges are both read where the store stands: an address
   in gvn's table is a value that was made on the way here, and what is known of a value here is true of it.
   Only in a function with an assumption (or a range given from outside): the facts are built the first time
   they are asked for. MCC_NOOFFAPART: off. */
static u32 offs_cands(u32 v, u32 blk, u32 ord, u32 *core, i64 *lo, i64 *hi)
{
    const i64 big = (i64)1 << 40;
    i64 o, ox;
    u32 n = 0, c = addr_base(ir_resolve(f, v), &o), s;
    const Ins *i;
    c = ir_resolve(f, c);
    core[n] = c, lo[n] = hi[n] = o, n++;
    i = &f->ins[c];
    if (i->op == OP_ADD && i->ty == IT_I64 && i->blk)
        for (s = 0; s < 2; s++) {
            u32 x = ir_resolve(f, s ? i->b : i->a), y = s ? i->a : i->b;
            Range r = range_of(y, blk, ord, 1);
            if (r.smin <= -big || r.smax >= big)
                continue;
            core[n] = ir_resolve(f, addr_base(x, &ox));
            if (ox <= -big || ox >= big || o <= -big || o >= big)
                continue;
            lo[n] = o + ox + r.smin;
            hi[n] = o + ox + r.smax;
            n++;
        }
    return n;
}

static int offsets_apart(u32 a, u32 sa, u32 b, u32 sb)
{
    static int off = -1;
    u32 ca[3], cb[3], na, nb, j, k, blk, ord;
    i64 la[3], ha[3], lb[3], hb[3];
    if (off < 0)
        off = getenv("MCC_NOOFFAPART") != 0;
    if (off || !rg_at || rg_state == 2)
        return 0;
    if (rg_state == 0) {
        u32 v, any = rf_nseed != 0;
        /* (ir_assumes: not one in the whole run, the usual case, and nothing is looked for. Functions read back
           from -flto objects are not counted: their stores are judged without this) */
        for (v = 1; v < f->nins && !any && ir_assumes; v++)
            any = f->ins[v].op == OP_ASSUME && f->ins[v].blk;
        if (!any) {
            rg_state = 2;
            return 0;
        }
        range_build_x(0); /* (gvn's own dominators stand: it changes no block) */
        rg_state = 1;
    }
    blk = f->ins[rg_at].blk;
    if (!blk || blk >= f->nblk || rpo_num[blk] == 0xffffffffU || !sa || !sb)
        return 0;
    ord = rg_at < rf_n ? rf_ord[rg_at] : 0;
    na = offs_cands(a, blk, ord, ca, la, ha);
    nb = offs_cands(b, blk, ord, cb, lb, hb);
    for (j = 0; j < na; j++)
        for (k = 0; k < nb; k++)
            if (ca[j] == cb[k] && (ha[j] + (i64)sa <= lb[k] || hb[k] + (i64)sb <= la[j]))
                return 1;
    return 0;
}

static void range_out(const Range *r, int ty, OptRange *o)
{
    (void)ty;
    o->smin = r->smin;
    o->smax = r->smax;
    o->umin = r->umin;
    o->umax = r->umax;
    o->zero_bits = r->tz;
    o->pow2 = (u8)(r->pow2z && r->umin > 0);
}

void opt_range_begin(Func *fn)
{
    f = fn;
    ir_resolve_all(f);
    range_build();
}

void opt_range(Func *fn, u32 v, u32 at_block, OptRange *out)
{
    Range r;
    f = fn;
    v = ir_resolve(f, v);
    if (!rf_built || at_block >= f->nblk || rpo_num[at_block] == 0xffffffffU)
        r = r_full(f->ins[v].ty == IT_I32 ? IT_I32 : IT_I64);
    else
        r = range_of(v, at_block, 0, 0);
    range_out(&r, f->ins[v].ty, out);
}

void opt_range_at(Func *fn, u32 v, u32 at_ins, OptRange *out)
{
    Range r;
    f = fn;
    v = ir_resolve(f, v);
    if (!rf_built || at_ins >= rf_n || !f->ins[at_ins].blk || rpo_num[f->ins[at_ins].blk] == 0xffffffffU)
        r = r_full(f->ins[v].ty == IT_I32 ? IT_I32 : IT_I64);
    else
        r = range_of(v, f->ins[at_ins].blk, rf_ord[at_ins], 0);
    range_out(&r, f->ins[v].ty, out);
}

void opt_range_seed(Func *fn, u32 v, i64 smin, i64 smax, u32 zero_bits)
{
    Range r;
    v = ir_resolve(fn, v);
    r = r_full(fn->ins[v].ty == IT_I32 ? IT_I32 : IT_I64);
    r.smin = smin;
    r.smax = smax;
    r.tz = (u8)(zero_bits > 63 ? 63 : zero_bits);
    if (rf_nseed == rf_capseed) {
        rf_capseed = rf_capseed ? rf_capseed * 2 : 16;
        rf_seed = (struct RSeed *)xrealloc(rf_seed, rf_capseed * sizeof *rf_seed);
    }
    rf_seed[rf_nseed].val = v;
    rf_seed[rf_nseed++].r = r;
}

void opt_range_end(void)
{
    range_free();
    free(rf_seed);
    rf_seed = 0;
    rf_nseed = rf_capseed = 0;
}


/* x86-64 host: what follows from the ranges (SPEC section 4, "what must follow"):
   - an operand known to be one number where it is read is that number (x == C assumed or tested; then the folder:
     a division by it is the constant's sequence), one known to be another value is that value;
   - a comparison the ranges decide is its result, and the branch on it goes one way;
   - x >> n arithmetic of a value known not negative is the logical shift, and the sign's copy (x >> 31) is 0: with
     the folder that is x / 2^n as one shift; the same value's extension to 64 bits is the zero extension;
   - x / y and x % y, unsigned or of a value not negative, with y known a power of two: a shift by ctz(y), a mask;
   - a mask that takes nothing away goes.
   Returns whether anything changed. MCC_NORANGEAPPLY: off; MCC_RANGELOG. */
static int range_apply(void)
{
    static int off = -1, log, nozext;
    u32 k, b, v, nx, n = 0, nplace = 0, nins0;
    if (off < 0) {
        off = getenv("MCC_NORANGEAPPLY") != 0;
        log = getenv("MCC_RANGELOG") != 0;
        nozext = getenv("MCC_RANGEZEXT") == 0;
    }
    if (off)
        return 0;
    ir_resolve_all(f);
    range_build();
    if (log && getenv("MCC_RANGELOG")[0] == '2')
        ir_dump(f);
    if (nrf <= 1 && !rf_nseed) {
        range_free();
        return 0;
    }
    nins0 = rf_n;
    for (k = 0; k < nrpo; k++) {
        Block *bb;
        b = rpo[k];
        bb = &f->blk[b];
        for (v = bb->first; v; v = nx) {
            Ins *i = &f->ins[v];
            u32 *ops, nops, o, ord, x, y;
            Range r, a;
            u64 c;
            int touched = 0;
            nx = i->next;
            if (v >= nins0 || i->op == OP_ASSUME)
                continue;
            ord = rf_ord[v];
            IR_OPS(f, i, ops, nops);
            for (o = 0; o < nops; o++) {
                u32 q;
                x = ir_resolve(f, ops[o]);
                if (x != ops[o]) {
                    ops[o] = x; /* (what an earlier step here replaced: the folder sees the new operand) */
                    touched = 1;
                }
                if (x >= nins0 || !rf_head[x])
                    continue;
                for (q = rf_head[x]; q; q = rf[q].next)
                    if (rf[q].eq && rf_valid(&rf[q], b, ord))
                        break;
                if (q) {
                    ops[o] = rf[q].eq;
                    touched = 1;
                    continue;
                }
                r = range_of(x, b, ord, 0);
                if (r.smin == r.smax) {
                    u32 kc = ir_const(f, f->ins[x].ty, (u64)r.smin);
                    i = &f->ins[v]; /* (a new constant may have moved the table, and ops with it) */
                    IR_OPS(f, i, ops, nops);
                    ops[o] = kc;
                    touched = 1;
                }
            }
            i = &f->ins[v];
            /* (every instruction, not only those with a fact of an operand two levels down or a phi one level down:
               a fact deeper, up to RF_DEPTH, decides comparisons in ultra's targets, and a range made of the
               instructions alone - a byte load, a mask, a shift - knows more than the folder did. Ultra's host tests
               without that test: emul2 1.29 -> 1.26 G instructions run, refmx 3.19 -> 3.12, targets 9.44 -> 9.27;
               compile time of ultra's host sources +0.01%, of mcc itself -0.1%, of libc and tests/c, x64c +0.14%:
               what the test saved in range_of is about what the code it removes cost the later passes) */
            if ((i->ty == IT_I32 || i->ty == IT_I64) && i->op != OP_PHI && i->op != OP_CALL && i->op != OP_XI) {
                if (ir_opcount_tab[i->op] != 1 && ir_opcount_tab[i->op] != 2)
                    goto fold;
                x = ir_resolve(f, i->a);
                y = ir_opcount_tab[i->op] == 2 ? ir_resolve(f, i->b) : 0;
                if (((i->op >= OP_EQ && i->op <= OP_UGE) || i->op == OP_SHR || i->op == OP_SAR || i->op == OP_AND ||
                     (i->op >= OP_SDIV && i->op <= OP_UREM)) && (f->ins[x].ty == IT_I32 || f->ins[x].ty == IT_I64)) {
                    /* one number whatever its operands are: a comparison the ranges decide, the sign of a value
                       not negative (as the folder writes x / 2), a mask of bits known 0 */
                    r = range_of(v, b, ord, 0);
                    if (r.smin == r.smax) {
                        ir_replace(f, v, ir_const(f, i->ty, (u64)r.smin));
                        n++;
                        continue;
                    }
                }
                if (i->op == OP_SAR && ir_is_const(f, y, &c)) {
                    a = range_of(x, b, ord, 0);
                    if (a.smin >= 0) {
                        if (c == (i->ty == IT_I32 ? 31u : 63u)) {
                            ir_replace(f, v, ir_const(f, i->ty, 0));
                            n++;
                            continue;
                        }
                        i->op = OP_SHR;
                        touched = 1;
                    }
                } else if (i->op == OP_SEXT32 && !nozext && f->ins[x].op != OP_PHI && !(f->ins[x].op == OP_ADD && f->ins[ir_resolve(f, f->ins[x].a)].op == OP_PHI)) {
                    /* (the zero extension. Not on the host unless asked, MCC_RANGEZEXT: the two cost the same there,
                       and iv_widen carries sign extensions, not zero extensions, through index arithmetic: ultra's
                       opt_ns ran 3.7% more instructions with this on) */
                    a = range_of(x, b, ord, 0);
                    if (a.smin >= 0) {
                        i->op = OP_ZEXT32;
                        nplace++; /* (nothing to fold after it) */
                    }
                } else if ((i->op == OP_UDIV || i->op == OP_UREM || i->op == OP_SDIV || i->op == OP_SREM) && !ir_is_const(f, y, &c)) {
                    Range d = range_of(y, b, ord, 0);
                    a = range_of(x, b, ord, 0);
                    if (d.pow2z && d.umin > 0 && (i->op == OP_UDIV || i->op == OP_UREM || (a.smin >= 0 && d.smin > 0))) {
                        u32 t;
                        if (i->op == OP_UDIV || i->op == OP_SDIV) {
                            t = ir_raw(f, OP_CTZ, i->ty, y, 0);
                            ir_insert_before(f, v, t);
                            i = &f->ins[v];
                            i->op = OP_SHR;
                            i->b = t;
                        } else {
                            {
                                /* (one at a time: with both in one list of arguments the compiler chooses whether
                                   i->ty is read before or after ir_const has moved the table) */
                                int ity = i->ty;
                                u32 ones = ir_const(f, ity, ity == IT_I32 ? 0xffffffffUL : ~(u64)0);
                                t = ir_raw(f, OP_ADD, ity, y, ones);
                            }
                            ir_insert_before(f, v, t);
                            i = &f->ins[v];
                            i->op = OP_AND;
                            i->b = t;
                        }
                        i->flags = 0;
                        n++;
                        continue;
                    }
                } else if (i->op == OP_AND && ir_is_const(f, y, &c) && c && !(c & (c + 1))) {
                    a = range_of(x, b, ord, 0);
                    if (a.umax <= c) {
                        ir_replace(f, v, x);
                        n++;
                        continue;
                    }
                }
            }
        fold:
            if (touched) {
                u32 nv = f->ins[v].op >= OP_ADD && f->ins[v].op <= OP_ASMOUT ? ir_fold_at(f, v) : 0; /* (as gvn: what the folder knows) */
                if (nv)
                    ir_replace(f, v, nv);
                n++;
            }
        }
        if (bb->arg && (bb->term == TERM_BR || bb->term == TERM_RET)) {
            u32 x = ir_resolve(f, bb->arg);
            u64 c;
            if (x < nins0 && !ir_is_const(f, x, &c) && (f->ins[x].ty == IT_I32 || f->ins[x].ty == IT_I64)) {
                Range r = range_of(x, b, RF_END, 0);
                if (r.smin == r.smax) {
                    bb->arg = ir_const(f, f->ins[x].ty, (u64)r.smin);
                    n++;
                }
            }
        }
    }
    if (log && (n || nplace))
        fprintf(stderr, "range %s: %lu facts, %lu changes, %lu sign extensions\n", f->name ? f->name : "?", (unsigned long)(nrf - 1),
                (unsigned long)n, (unsigned long)nplace);
    range_free();
    return n != 0;
}

/* ---- a loop that runs a known number of times, as that many copies ----
   x86-64 host, -O3. The parser unrolls a loop whose count it can read (UNROLL_HOST_N); a count that became a constant
   later (a function with the count as an argument, now part of its caller; a bound read from a constant table) left
   a loop. Here: a loop with one way in and one way back, a counter from a constant by a constant step, and a way
   out on a comparison of the counter with a constant. The first trip that leaves is worked out (trip k: the counter
   is first + k * step), and so many copies of the loop are put in front of it, each run once (unswitch_one's copy).
   Nothing rests on the count: the copies keep their tests, which gvn and simplify_cfg then fold with the counter
   a constant in each, and the loop itself is no longer reached. At most PEEL_N copies, PEEL_INS instructions
   (more where all of it will fold), in functions of at most PEEL_FN instructions: 1% on ultra's compile time.
   MCC_NOPEEL: off; MCC_PEELLOG; MCC_PEELFN, MCC_PEELWORK: the limits. */
#define PEEL_N 16
#define PEEL_INS 200 /* (the copies stay as code unless they fold, and the register allocator's time grows faster than
                        the function: 600 here was 2.5% on ultra's compile time for nothing measured in its run time) */
#define PEEL_INS_PURE 600
#define PEEL_N_PURE 64 /* ... where the loop writes nothing and reads only constant tables: all of it folds */
#define PEEL_TOTAL 2400
#define PEEL_FN 4000 /* not in a function of more instructions than this: the folding afterwards reads all of it several times */
#define PEEL_WORK 60000 /* copies times the function's instructions (each copy reads the function through: a function of
                           30000 instructions, ultra's tests, took 20% longer to compile for five small loops) */

static int peel_cmp(int op, int ty, u64 a, u64 b)
{
    i64 sa = ty == IT_I32 ? (i64)(i32)(u32)a : (i64)a, sb = ty == IT_I32 ? (i64)(i32)(u32)b : (i64)b;
    if (ty == IT_I32)
        a = (u32)a, b = (u32)b;
    switch (op) {
    case OP_EQ: return a == b;
    case OP_NE: return a != b;
    case OP_SLT: return sa < sb;
    case OP_SLE: return sa <= sb;
    case OP_SGT: return sa > sb;
    case OP_SGE: return sa >= sb;
    case OP_ULT: return a < b;
    case OP_ULE: return a <= b;
    case OP_UGT: return a > b;
    }
    return a >= b;
}

/* What only the assumptions read (their conditions' code, which opt_drop_assumes takes out with them) does not count
   towards a loop's size: an assumption must not decide which loop is unrolled. 1 by instruction; 0 if the unit has
   no assumption. */
static u8 *assume_only(void)
{
    u32 n, v, sp = 0, *uses, *stack, *ops, k, no;
    u8 *only;
    if (!ir_assumes)
        return 0;
    uses = count_uses(&n);
    only = (u8 *)xmalloc(n + 1);
    stack = (u32 *)xmalloc((n + 1) * sizeof(u32));
    memset(only, 0, n + 1);
    for (v = 1; v < n; v++)
        if (f->ins[v].op == OP_ASSUME && f->ins[v].blk)
            only[v] = 1, stack[sp++] = v;
    while (sp) {
        Ins *i = &f->ins[stack[--sp]];
        IR_OPS(f, i, ops, no);
        for (k = 0; k < no; k++) {
            u32 x = ir_resolve(f, ops[k]);
            if (x < n && uses[x] && --uses[x] == 0 && !only[x] && f->ins[x].blk && f->ins[x].op != OP_PHI && is_pure(f->ins[x].op))
                only[x] = 1, stack[sp++] = x;
        }
    }
    free(uses);
    free(stack);
    return only;
}

static u32 peel_find(u32 room, u32 work, u32 *trips)
{
    u8 *aonly = assume_only();
    u32 an = aonly ? f->nins : 0;
    u32 nb = f->nblk, *mark, *stack, *lblk, nl, li, k, p, q, v, sp, h;
    compute_dom();
    mark = (u32 *)xmalloc((size_t)nb * 3 * sizeof(u32));
    stack = mark + nb;
    lblk = stack + nb; /* (the loop's blocks: what is done per loop is by its size) */
    memset(mark, 0, (size_t)nb * sizeof(u32));
    for (k = nrpo; k-- > 0;) {
        u32 size = 0, pre = 0, lat = 0, nback = 0, nout = 0, best = 0xffffffffU, x;
        Block *hb;
        int ok = 1, pure = 1;
        h = rpo[k];
        hb = &f->blk[h];
        if (h == 1 || hb->nounroll)
            continue;
        for (p = 0; p < hb->npreds; p++) {
            q = hb->preds[p];
            if (rpo_num[q] != 0xffffffffU && dominates(h, q))
                lat = q, nback++;
            else
                pre = q, nout++;
        }
        if (nback != 1 || nout != 1 || rpo_num[pre] == 0xffffffffU)
            continue;
        if (f->blk[lat].term == TERM_BR && f->blk[lat].succ[0] == f->blk[lat].succ[1])
            continue;
        sp = 0;
        mark[h] = h;
        nl = 0;
        lblk[nl++] = h;
        if (lat != h)
            stack[sp++] = lat;
        while (sp && ok) {
            x = stack[--sp];
            if (mark[x] == h)
                continue;
            mark[x] = h;
            lblk[nl++] = x;
            for (p = 0; p < f->blk[x].npreds; p++) {
                q = f->blk[x].preds[p];
                if (rpo_num[q] == 0xffffffffU)
                    ok = 0;
                else if (mark[q] != h && sp < nb)
                    stack[sp++] = q;
                else if (mark[q] != h)
                    ok = 0;
            }
        }
        for (li = 0; li < nl && ok; li++) {
            Block *bb = &f->blk[p = lblk[li]];
            if (rpo_num[p] == 0xffffffffU || (bb->term != TERM_JMP && bb->term != TERM_BR) || !dominates(h, p)) {
                ok = 0;
                break;
            }
            for (v = bb->phis; v; v = f->ins[v].next)
                size++;
            for (v = bb->first; v && ok; v = f->ins[v].next) {
                Ins *i = &f->ins[v];
                if (!(v < an && aonly[v]))
                    size++;
                if ((i->op == OP_CALL && (i->flags & (IF_ALLOCA | IF_ASM))) ||
                    (ir_opcount_tab[i->op] == 255 && i->op != OP_CALL && i->op != OP_XI) || i->op == OP_COPY || i->op == OP_NOP)
                    ok = 0;
                if (i->op == OP_CALL || i->op == OP_XI || i->op == OP_STORE || i->op == OP_VSTORE || i->op == OP_MEMCPY ||
                    i->op == OP_MEMZERO || i->op == OP_VLOAD ||
                    (i->ty != IT_I32 && i->ty != IT_I64 && i->ty != IT_F32 && i->ty != IT_F64 && i->ty != IT_VOID))
                    pure = 0;
                if (i->op == OP_LOAD && pure) {
                    const Ins *r = &f->ins[root_of(ir_resolve(f, i->a), 0)];
                    if (r->op != OP_ADDR || !opt_obj || r->a >= opt_obj->nsyms || opt_obj->syms[r->a].sec != SEC_CONST ||
                        opt_obj->syms[r->a].weak)
                        pure = 0;
                }
            }
        }
        if (!ok || !size)
            continue;
        /* the first trip on which a test of a counter leaves */
        for (li = 0; li < nl; li++) {
            Block *bb = &f->blk[p = lblk[li]];
            u32 c, cx, ph;
            int inv, out0, out1, sw = 0;
            u64 kc, c0, st;
            Ins *ci, *pi_, *ni;
            if (bb->term != TERM_BR || !bb->arg || bb->succ[0] == bb->succ[1])
                continue;
            out0 = mark[bb->succ[0]] != h;
            out1 = mark[bb->succ[1]] != h;
            if (out0 == out1)
                continue;
            c = unsw_base(bb->arg, &inv);
            ci = &f->ins[c];
            if (ci->op < OP_EQ || ci->op > OP_UGE)
                continue;
            cx = ir_resolve(f, ci->a);
            if (!ir_is_const(f, ir_resolve(f, ci->b), &kc)) {
                if (!ir_is_const(f, cx, &kc))
                    continue;
                cx = ir_resolve(f, ci->b);
                sw = 1;
            }
            /* cx: a counter of this loop, or its next value */
            for (ph = hb->phis; ph; ph = f->ins[ph].next) {
                u32 next, init, sx, lp = hb->preds[0] == lat ? 0 : 1;
                int isnext;
                pi_ = &f->ins[ph];
                if ((pi_->ty != IT_I32 && pi_->ty != IT_I64) || pi_->b != 2)
                    continue;
                next = ir_resolve(f, f->xargs[pi_->a + lp]);
                init = ir_resolve(f, f->xargs[pi_->a + 1 - lp]);
                if (cx != ph && cx != next)
                    continue;
                isnext = cx == next;
                ni = &f->ins[next];
                if (ni->op != OP_ADD || ni->ty != pi_->ty || !ir_is_const(f, init, &c0))
                    break;
                sx = ir_resolve(f, ni->a) == ph ? ir_resolve(f, ni->b) : ir_resolve(f, ni->b) == ph ? ir_resolve(f, ni->a) : 0;
                if (!sx || !ir_is_const(f, sx, &st) || !st)
                    break;
                for (q = 0; q < PEEL_N_PURE && q < best; q++) {
                    u64 val = c0 + (u64)(q + (u32)isnext) * st;
                    int r = sw ? peel_cmp(ci->op, pi_->ty, kc, val) : peel_cmp(ci->op, pi_->ty, val, kc);
                    if (((r != 0) != (inv != 0)) == (out0 != 0)) {
                        best = q;
                        break;
                    }
                }
                break;
            }
        }
        if (best == 0xffffffffU || best + 1 > (pure ? PEEL_N_PURE : PEEL_N) || (u64)(best + 1) * size > (pure ? PEEL_INS_PURE : PEEL_INS) ||
            (u64)(best + 1) * size > room || (u64)(best + 1) * f->nins > work)
            continue;
        *trips = best + 1;
        if (getenv("MCC_PEELLOG"))
            fprintf(stderr, "peel %s: loop at b%lu, %lu instructions, %lu copies%s\n", f->name ? f->name : "?", (unsigned long)h,
                    (unsigned long)size, (unsigned long)(best + 1), pure ? " (reads constants only)" : "");
        free(mark);
        free(aonly);
        return h;
    }
    free(mark);
    free(aonly);
    return 0;
}

static int const_loads(void);
static void peel_loops(Func *fn)
{
    static int off = -1;
    u32 room = PEEL_TOTAL, work = PEEL_WORK, h, t, k, n;
    int slots = 0, rounds = 0;
    if (off < 0)
        off = getenv("MCC_NOPEEL") != 0;
    if (off || fn->nins > (getenv("MCC_PEELFN") ? (u32)atoi(getenv("MCC_PEELFN")) : PEEL_FN))
        return;
    if (getenv("MCC_PEELWORK"))
        work = (u32)atoi(getenv("MCC_PEELWORK"));
    f = fn;
    ir_resolve_all(f);
    while (rounds++ < 4 && (h = peel_find(room, work, &t)) != 0) {
        /* every loop that can be found now, then the folding once for all of them (a function of tests with eight
           such loops was read through eight times); a loop inside a copy is found in the next round */
        u32 nloops = 0;
        do {
            u32 used = 0;
            for (k = 0; k < t; k++) {
                work = work > f->nins ? work - f->nins : 0;
                n = unswitch_one(0, 0, 0, &slots, h);
                if (!n)
                    break;
                used += n;
                f->copies = 1;
                ir_resolve_all(f);
                f = fn;
            }
            room = used < room ? room - used : 0;
        } while (++nloops < 16 && (h = peel_find(room, work, &t)) != 0);
        if (slots) {
            opt_promote(f);
            f->copies = 1;
            ir_resolve_all(f);
            f = fn;
            slots = 0;
        }
        gvn();
        ir_resolve_all(f);
        /* the copies' tests fold, then what they read from constant tables, then what that decides */
        for (k = 0; k < 6; k++) {
            int more;
            compute_dom();
            more = simplify_cfg();
            if (more) {
                ir_resolve_all(f);
                gvn();
                ir_resolve_all(f);
            }
            if (const_loads()) {
                ir_resolve_all(f);
                gvn();
                ir_resolve_all(f);
                more = 1;
            }
            if (!more)
                break;
        }
        opt_dce(f);
        if (getenv("MCC_PEELLOG") && atoi(getenv("MCC_PEELLOG")) > 1)
            ir_dump(f);
    }
}

static void unswitch(Func *fn)
{
    static int off = -1, minbr = 2, per = UNSW_PER;
    u32 room = UNSW_TOTAL, n;
    int slots = 0, any = 0, rounds = 0;
    if (off < 0) {
        off = getenv("MCC_NOUNSWITCH") != 0;
        if (getenv("MCC_UNSWMIN"))
            minbr = atoi(getenv("MCC_UNSWMIN"));
        unsw_nocmp = getenv("MCC_UNSWCMP") == 0;
        unsw_sel = getenv("MCC_NOUNSWSEL") == 0;
        if (getenv("MCC_UNSWPER"))
            per = atoi(getenv("MCC_UNSWPER"));
    }
    if (off)
        return;
    f = fn;
    if (getenv("MCC_UNSWSKIP") && f->name && strstr(getenv("MCC_UNSWSKIP"), f->name))
        return; /* (debugging: not in the functions named) */
    ir_resolve_all(f);
    while (rounds++ < 6 && (n = unswitch_one(room, (u32)minbr, (u32)per, &slots, 0)) != 0) {
        any = 1;
        room = n < room ? room - n : 0;
        if (getenv("MCC_UNSWLOG") && atoi(getenv("MCC_UNSWLOG")) > 3)
            ir_dump(f);
        f->copies = 1;
        ir_resolve_all(f);
        compute_dom(); /* (simplify_cfg's forward_phi_blocks reads it: the copy's blocks have none yet, stale ones of
                          earlier block numbers made a copied header seem not to dominate its loop, and its phis went) */
        simplify_cfg();
        ir_resolve_all(f);
        opt_dce(f);
        f = fn;
    }
    if (!any)
        return;
    if (slots) {
        opt_promote(f);
        f->copies = 1;
        ir_resolve_all(f);
        f = fn;
    }
    gvn();
    ir_resolve_all(f);
    compute_dom();
    if (simplify_cfg()) {
        ir_resolve_all(f);
        gvn();
        ir_resolve_all(f);
    }
    opt_dce(f);
    /* a loop of one block that is now come to straight from a branch (the test before it went: it was on the value)
       gets a block of its own before it, which the vectoriser wants (opt_vec.c, try_loop) */
    {
        u32 l, nb0 = f->nblk;
        for (l = 2; l < nb0; l++) {
            Block *lb = &f->blk[l];
            u32 P, N, q, pi;
            if (lb->term != TERM_BR || lb->npreds != 2 || (lb->succ[0] != l && lb->succ[1] != l) || lb->succ[0] == lb->succ[1])
                continue;
            pi = lb->preds[0] == l ? 1 : 0;
            P = lb->preds[pi];
            if (P == l || f->blk[P].term != TERM_BR || f->blk[P].succ[0] == f->blk[P].succ[1])
                continue;
            N = ir_new_block(f);
            f->blk[N].freq = f->blk[P].freq < f->blk[l].freq || !f->blk[l].freq ? f->blk[P].freq : f->blk[l].freq;
            f->blk[N].term = TERM_JMP;
            f->blk[N].succ[0] = l;
            ir_add_pred(f, N, P);
            for (q = 0; q < 2; q++)
                if (f->blk[P].succ[q] == l)
                    f->blk[P].succ[q] = N;
            f->blk[l].preds[pi] = N;
        }
    }
}

static void iv_reduce(Func *fn);

/* p + k (or p - k) made before the block's last reads of p, and read only after them (*pc++: the next pc, then *pc):
   made after them instead, so that p is dead where p + k is born and the two can share a register (the switch of
   an interpreter: every case copied the next pc into pc's register on its way back). MCC_NOINCSINK: off. */
static void inc_sink(Func *fn)
{
    static int off = -1;
    u32 b, v, nx;
    if (off < 0)
        off = getenv("MCC_NOINCSINK") != 0;
    if (off)
        return;
    f = fn;
    for (v = 1; v < f->nins; v++)
        f->ins[v].aux = 0;
    for (b = 1; b < f->nblk; b++) {
        Block *bb = &f->blk[b];
        if (bb->term == TERM_NONE)
            continue;
        for (v = bb->first; v; v = nx) {
            Ins *i = &f->ins[v];
            u32 p, u, last = 0, *ops, n, k;
            u64 c;
            int used_before = 0;
            nx = i->next;
            if (i->aux)
                continue; /* moved once already (two increments of one p would leap over each other for ever) */
            if ((i->op != OP_ADD && i->op != OP_SUB) || (i->ty != IT_I32 && i->ty != IT_I64) || !ir_is_const(f, i->b, &c))
                continue;
            p = ir_resolve(f, i->a);
            if (f->ins[p].op == OP_CONST)
                continue;
            /* the last instruction of the block that reads p, and whether one before it reads v */
            for (u = i->next; u; u = f->ins[u].next) {
                Ins *ui = &f->ins[u];
                int rp = 0, rv = 0;
                IR_OPS(f, ui, ops, n);
                for (k = 0; k < n; k++) {
                    u32 o = ir_resolve(f, ops[k]);
                    rp |= o == p;
                    rv |= o == v;
                }
                if (ui->op == OP_CALL) {
                    u32 o = ir_resolve(f, ui->c);
                    rp |= o == p;
                    rv |= o == v;
                }
                if (rv && !rp)
                    used_before = 1;
                if (rp) {
                    if (used_before || rv)
                        break;
                    last = u;
                }
            }
            if (!last || used_before || u)
                continue;
            ir_remove(f, v);
            if (f->ins[last].next)
                ir_insert_before(f, f->ins[last].next, v);
            else
                ir_append(f, b, v);
            f->ins[v].aux = 1;
        }
    }
}

/* Several sums p + constant of one p, and from some place on nothing else reads p: one of them (one that is a value
   anyway, not only an address) is made there, and the others from it, (p + k) + (c - k), so that p ends where p + k
   begins and the two share a register (p a phi: a value that goes round a loop). The folding of (p + 4) + 4 into p + 8 kept an interpreter's pc alive beside
   pc + 4 through every case of its switch (a second register, and a copy back at the end of each case), and its
   sp beside sp - 8 in each case. Within a block when p is not read after it; else every reader of p outside the
   block has to be such a sum in a block this one dominates. MCC_NOADDCHAIN: off. */
static int ac_sum(u32 v, u32 p)
{
    const Ins *i = &f->ins[v];
    return i->op == OP_ADD && (i->ty == IT_I32 || i->ty == IT_I64) && f->ins[ir_resolve(f, i->b)].op == OP_CONST &&
           (p ? ir_resolve(f, i->a) == p : f->ins[ir_resolve(f, i->a)].op != OP_CONST);
}

static int add_chain(Func *fn)
{
    static int off = -1;
    u32 b, v, w, k, n, *ops, *start, *list, *ustart, *ulist, *pos, *livein, *stack, nins, nu = 0, p, made = 0;
    u8 *isval;
    if (off < 0)
        off = getenv("MCC_NOADDCHAIN") != 0;
    if (off)
        return 0;
    f = fn;
    nins = f->nins;
    /* the sums p + constant of each p that goes round a loop (a phi: its register is the one its next value wants);
       list[start[p] .. start[p + 1] - 1] once filled, block by block in the blocks' order */
    start = (u32 *)xmalloc((nins + 2) * sizeof(u32));
    memset(start, 0, (nins + 2) * sizeof(u32));
    n = 0;
#define AC_P(v) (ac_sum(v, 0) && f->ins[ir_resolve(f, f->ins[v].a)].op == OP_PHI)
    for (b = 1; b < f->nblk; b++)
        if (f->blk[b].term != TERM_NONE)
            for (v = f->blk[b].first; v; v = f->ins[v].next)
                if (AC_P(v)) {
                    start[ir_resolve(f, f->ins[v].a) + 2]++;
                    n++;
                }
    for (v = 0, k = 0; v < nins; v++)
        k |= start[v + 2] > 1;
    if (!k) {
        free(start);
        return 0;
    }
    for (v = 1; v < nins + 2; v++)
        start[v] += start[v - 1];
    list = (u32 *)xmalloc((n + 1) * sizeof(u32));
    for (b = 1; b < f->nblk; b++)
        if (f->blk[b].term != TERM_NONE)
            for (v = f->blk[b].first; v; v = f->ins[v].next)
                if (AC_P(v))
                    list[start[ir_resolve(f, f->ins[v].a) + 1]++] = v;
#undef AC_P
    /* where each of those p is read: the block, or with the top bit the block a phi takes it from; and which
       values are read as values (1: not only as the address of a load or store, or by such a sum), or in another
       block than their own (2) */
    ustart = (u32 *)xmalloc((nins + 2) * sizeof(u32));
    isval = (u8 *)xmalloc(nins);
    ulist = 0;
    for (k = 0; k < 2; k++) { /* count, then fill */
        u32 j;
        if (k == 0) {
            memset(ustart, 0, (nins + 2) * sizeof(u32));
            memset(isval, 0, nins);
        } else {
            for (v = 1; v < nins + 2; v++)
                ustart[v] += ustart[v - 1];
            ulist = (u32 *)xmalloc((nu + 1) * sizeof(u32));
        }
#define AC_USE(x, at) \
    if ((x) < nins && start[(x) + 1] - start[x] > 1) { \
        if (k == 0) { \
            ustart[(x) + 2]++; \
            nu++; \
        } else { \
            ulist[ustart[(x) + 1]++] = (at); \
        } \
    }
        for (b = 1; b < f->nblk; b++) {
            Block *ub = &f->blk[b];
            if (ub->term == TERM_NONE)
                continue;
            for (v = ub->phis; v; v = f->ins[v].next)
                for (j = 0; j < f->ins[v].b; j++) {
                    u32 x = ir_resolve(f, f->xargs[f->ins[v].a + j]);
                    AC_USE(x, ub->preds[j] | 0x80000000U)
                    if (x < nins)
                        isval[x] |= 1;
                }
            for (v = ub->first; v; v = f->ins[v].next) {
                Ins *i = &f->ins[v];
                int addr = i->op == OP_LOAD || i->op == OP_STORE, sum = k == 0 && ac_sum(v, 0);
                IR_OPS(f, i, ops, n);
                for (j = 0; j < n; j++) {
                    u32 x = ir_resolve(f, ops[j]);
                    AC_USE(x, b)
                    if (k == 0 && x < nins)
                        isval[x] |= (u8)((!(j == 0 && addr) && !sum) | (f->ins[x].blk != b) << 1);
                }
                if (i->op == OP_CALL) {
                    u32 x = ir_resolve(f, i->c);
                    AC_USE(x, b)
                    if (x < nins)
                        isval[x] |= 1;
                }
            }
            if (ub->arg) {
                u32 x = ir_resolve(f, ub->arg);
                AC_USE(x, b)
                if (x < nins)
                    isval[x] |= 1;
            }
        }
#undef AC_USE
    }
    compute_dom();
    pos = (u32 *)xmalloc(nins * sizeof(u32));
    livein = (u32 *)xmalloc(f->nblk * 2 * sizeof(u32)); /* [b] == p: p is live into b; [nblk + b] == p: out of it */
    memset(livein, 0, f->nblk * 2 * sizeof(u32));
    stack = (u32 *)xmalloc(f->nblk * sizeof(u32));
    for (p = 1; p < nins; p++) {
        u32 pb = f->ins[p].blk, sp = 0, nuse = ustart[p + 1] - ustart[p], lastb = 0, kb;
        int ty;
        if (start[p + 1] - start[p] < 2)
            continue;
        ty = f->ins[list[start[p]]].ty;
        for (k = start[p]; k < start[p + 1] && f->ins[list[k]].ty == ty; k++)
            ;
        if (k < start[p + 1])
            continue;
        /* where p is alive: from each place it is read, back to where it is made */
        for (k = ustart[p]; k < ustart[p + 1]; k++) {
            u32 x = ulist[k] & 0x7fffffffU;
            if (ulist[k] & 0x80000000U)
                livein[f->nblk + x] = p;
            if (x != pb && livein[x] != p) {
                livein[x] = p;
                stack[sp++] = x;
            }
        }
        while (sp) {
            u32 x = stack[--sp];
            for (k = 0; k < f->blk[x].npreds; k++) {
                u32 q = f->blk[x].preds[k];
                livein[f->nblk + q] = p;
                if (q != pb && livein[q] != p) {
                    livein[q] = p;
                    stack[sp++] = q;
                }
            }
        }
        for (kb = start[p]; kb < start[p + 1]; kb++) {
            Block *bb;
            u32 lastx = 0, np = 0, base = 0, nsum = 0, inblock = 0, u, outside = 0;
            int liveout, ok = 1;
            b = f->ins[list[kb]].blk;
            if (b == lastb || !ac_sum(list[kb], p))
                continue;
            lastb = b;
            bb = &f->blk[b];
            if (bb->term == TERM_NONE || rpo_num[b] == 0xffffffffU || (bb->arg && ir_resolve(f, bb->arg) == p))
                continue;
            liveout = livein[f->nblk + b] == p;
            /* the block: the last place where something other than such a sum reads p */
            for (u = bb->first; u; u = f->ins[u].next) {
                Ins *ui = &f->ins[u];
                u32 r = 0;
                np++;
                if (u < nins)
                    pos[u] = np;
                IR_OPS(f, ui, ops, n);
                for (k = 0; k < n; k++)
                    r += ir_resolve(f, ops[k]) == p;
                if (ui->op == OP_CALL)
                    r += ir_resolve(f, ui->c) == p;
                inblock += r;
                if (r && !(u < nins && ac_sum(u, p) && r == 1))
                    lastx = np;
            }
            /* the sums after that place; one elsewhere has to be in a block this one dominates when p lives on */
            for (k = start[p]; k < start[p + 1] && ok; k++) {
                w = list[k];
                if (!ac_sum(w, p))
                    continue; /* (made from another sum by now) */
                if (f->ins[w].blk == b)
                    nsum += pos[w] > lastx;
                else if (rpo_num[f->ins[w].blk] == 0xffffffffU || !dominates(b, f->ins[w].blk))
                    ok = !liveout;
                else
                    outside++;
            }
            if (!ok || !nsum || nsum + (liveout ? outside : 0) < 2 || (liveout && nuse != inblock + outside))
                continue;
            /* the one the others are made from: the first that is a value anyway */
            for (u = bb->first; u && !base; u = f->ins[u].next)
                if (u < nins && pos[u] > lastx && ac_sum(u, p) && (isval[u] & (liveout ? 1 : 3)))
                    base = u;
            if (!base)
                continue;
            /* it goes in front of the first of the sums after that place */
            for (u = bb->first; u; u = f->ins[u].next)
                if (u < nins && pos[u] > lastx && ac_sum(u, p))
                    break;
            if (u != base) {
                ir_remove(f, base);
                ir_insert_before(f, u, base);
            }
            for (k = start[p]; k < start[p + 1]; k++) {
                u64 cv = 0, cw = 0;
                u32 nc;
                w = list[k];
                if (w == base || !ac_sum(w, p) || (f->ins[w].blk == b ? pos[w] <= lastx : !liveout))
                    continue;
                ir_is_const(f, ir_resolve(f, f->ins[base].b), &cv);
                ir_is_const(f, ir_resolve(f, f->ins[w].b), &cw);
                nc = ir_const(f, ty, cw - cv);
                f->ins[w].a = base;
                f->ins[w].b = nc;
                nuse--;
                made = 1;
            }
        }
    }
    free(stack);
    free(livein);
    free(pos);
    free(isval);
    free(ulist);
    free(ustart);
    free(list);
    free(start);
    return (int)made;
}

/* A run of steps y = (x >> 1) ^ (K & -(x & 1)), each fed by the one before (a crc taken bit by bit, its loop of 8
   unrolled): every step is linear over GF(2), so n of them are (x >> n) ^ the sum over the low n bits of x of
   (-(x >> i & 1) & T[i]), T[i] what the steps make of bit i alone. The terms do not wait for each other: the chain
   of 4 n operations in a row becomes n short ones side by side and a tree of xors (the count stays about the
   same). MCC_NOLFSR: off. */
#define LF_MAX 64
static int lf_step(u32 v, const u32 *uses, u32 nuses, u32 *x, u64 *kk, u32 *part)
{
    const Ins *i = &f->ins[v];
    int s;
    if (i->op != OP_XOR || (i->ty != IT_I32 && i->ty != IT_I64) || !i->blk)
        return 0;
    for (s = 0; s < 2; s++) {
        u32 sh = ir_resolve(f, s ? i->b : i->a), m = ir_resolve(f, s ? i->a : i->b), ng, bit, xx;
        const Ins *si = &f->ins[sh], *mi = &f->ins[m], *ni, *bi;
        u64 c;
        if (sh >= nuses || m >= nuses)
            continue;
        if (si->op != OP_SHR || si->ty != i->ty || !ir_is_const(f, ir_resolve(f, si->b), &c) || c != 1 || uses[sh] != 1 ||
            mi->op != OP_AND || mi->ty != i->ty || uses[m] != 1 || si->blk != i->blk || mi->blk != i->blk)
            continue;
        if (ir_is_const(f, ir_resolve(f, mi->b), kk))
            ng = ir_resolve(f, mi->a);
        else if (ir_is_const(f, ir_resolve(f, mi->a), kk))
            ng = ir_resolve(f, mi->b);
        else
            continue;
        ni = &f->ins[ng];
        if (ng >= nuses || ni->ty != i->ty || uses[ng] != 1 || ni->blk != i->blk)
            continue;
        if (ni->op == OP_NEG)
            bit = ir_resolve(f, ni->a);
        else if (ni->op == OP_SUB && ir_is_const(f, ir_resolve(f, ni->a), &c) && c == 0)
            bit = ir_resolve(f, ni->b);
        else
            continue;
        bi = &f->ins[bit];
        if (bit >= nuses || bi->op != OP_AND || bi->ty != i->ty || uses[bit] != 1 || bi->blk != i->blk)
            continue;
        if (ir_is_const(f, ir_resolve(f, bi->b), &c) && c == 1)
            xx = ir_resolve(f, bi->a);
        else if (ir_is_const(f, ir_resolve(f, bi->a), &c) && c == 1)
            xx = ir_resolve(f, bi->b);
        else
            continue;
        if (xx != ir_resolve(f, si->a))
            continue;
        *x = xx;
        part[0] = sh;
        part[1] = m;
        part[2] = ng;
        part[3] = bit;
        return 1;
    }
    return 0;
}

static void lfsr_chain(Func *fn)
{
    static int off = -1;
    u32 b, v, pv, nuses, *uses = 0;
    if (off < 0)
        off = getenv("MCC_NOLFSR") != 0;
    if (off)
        return;
    f = fn;
    for (b = 1; b < f->nblk; b++) {
        Block *bb = &f->blk[b];
        if (bb->term == TERM_NONE)
            continue;
        for (v = bb->last; v; v = pv) {
            u32 step[LF_MAX], part[LF_MAX][4], x, n = 0, k, j, cur, term[LF_MAX + 1], nt = 0, x0;
            u64 K[LF_MAX], T, mask;
            int ty = f->ins[v].ty, bits = ty == IT_I32 ? 32 : 64;
            pv = f->ins[v].prev;
            if (f->ins[v].op != OP_XOR || (ty != IT_I32 && ty != IT_I64))
                continue;
            {
                int oa = f->ins[ir_resolve(f, f->ins[v].a)].op, ob = f->ins[ir_resolve(f, f->ins[v].b)].op;
                if (!((oa == OP_SHR && ob == OP_AND) || (oa == OP_AND && ob == OP_SHR)))
                    continue;
            }
            if (!uses)
                uses = count_uses(&nuses);
            if (v >= nuses)
                continue;
            /* the steps, last first: each but the last read by the next one's shift and its low bit only */
            for (cur = v; n < LF_MAX && cur < nuses && f->ins[cur].ty == ty && f->ins[cur].blk == b &&
                          (n == 0 || uses[cur] == 2) && lf_step(cur, uses, nuses, &x, &K[n], part[n]); cur = x)
                step[n++] = cur;
            if (n < 3 || n >= (u32)bits)
                continue;
            x0 = ir_resolve(f, f->ins[part[n - 1][0]].a);
            mask = ty == IT_I32 ? 0xffffffffUL : ~(u64)0;
            /* the instruction the walk goes on from: the one before the whole run */
            for (pv = f->ins[v].prev; pv; pv = f->ins[pv].prev) {
                for (k = 0; k < n; k++)
                    if (pv == step[k] || pv == part[k][0] || pv == part[k][1] || pv == part[k][2] || pv == part[k][3])
                        break;
                if (k == n)
                    break;
            }
            for (k = 0; k < n; k++) {
                for (j = 0; j < 4; j++)
                    ir_remove(f, part[k][j]);
                if (k)
                    ir_remove(f, step[k]);
            }
#define LF_NEW(op, a, bv) (cur = ir_raw(f, op, ty, a, bv), ir_insert_before(f, v, cur), cur)
            term[nt++] = LF_NEW(OP_SHR, x0, ir_const(f, ty, n));
            for (k = 0; k < n; k++) {
                u32 t;
                T = (u64)1 << k;
                for (j = n; j-- > 0;) /* (step[n - 1] is the first to run) */
                    T = ((T >> 1) ^ (K[j] & (0 - (T & 1)))) & mask;
                if (!T)
                    continue;
                t = k ? LF_NEW(OP_SHR, x0, ir_const(f, ty, k)) : x0;
                t = LF_NEW(OP_AND, t, ir_const(f, ty, 1));
                t = LF_NEW(OP_NEG, t, 0);
                t = LF_NEW(OP_AND, t, ir_const(f, ty, T));
                term[nt++] = t;
            }
            /* the xors, as a tree; the last is v itself */
            while (nt > 2) {
                u32 m = 0;
                for (k = 0; k + 1 < nt; k += 2)
                    term[m++] = LF_NEW(OP_XOR, term[k], term[k + 1]);
                if (k < nt)
                    term[m++] = term[k];
                nt = m;
            }
#undef LF_NEW
            f->ins[v].a = term[0];
            {
                u32 kv_ = nt > 1 ? term[1] : ir_const(f, ty, 0);
                f->ins[v].b = kv_;
            }
        }
    }
    free(uses);
}

void opt_finish(Func *fn)
{
    u32 saved = ir_loc;
    ir_loc = 0;
    finish_passes(fn);
    if (opt_arch == ARCH_X64 && !opt_dev_fn && !opt_cuda && opt_level >= 2) {
        iv_widen(fn);
        iv_reduce(fn);
        addr_shape(fn);
        br_bools(fn);
    }
    if (!opt_dev_fn && !opt_cuda && opt_level >= 2) {
        lfsr_chain(fn);
        inc_sink(fn);
        if (add_chain(fn))
            inc_sink(fn); /* (the sums made over: (p + 4) + 4 after the last read of p + 4) */
    }
    ir_loc = saved;
}

/* x86-64 host, last before selection (the vectoriser and the inliner know a loop by its 32-bit counter): a 32-bit
   counter i that the loop reads widened ((long)i: an index) becomes a 64-bit counter, and i its low half, when
   i + step is known not to wrap: the loop goes round only while i + step < n (so the next i + 1 fits; the first i
   is a constant, known small, or was compared the same way before the loop), or the header leaves unless i < n.
   The widening was an instruction every trip (movslq). MCC_NOIVWIDEN: off; MCC_IVWLOG: what was done. */
#define IVW_MAX 256

/* what holds of x on the edge taken when the condition c is true (taken) or false: 1 x < *o, 2 x <= *o, 3 x > *o,
   4 x >= *o (32-bit, signed), 0 nothing known */
static int ivw_rel(u32 c, int taken, u32 x, u32 *o)
{
    Ins *i = &f->ins[c];
    u32 a, b;
    int r;
    if (i->op < OP_SLT || i->op > OP_SGE)
        return 0;
    a = ir_resolve(f, i->a);
    b = ir_resolve(f, i->b);
    if (f->ins[a].ty != IT_I32)
        return 0;
    r = i->op - OP_SLT + 1;
    if (a == x) {
        *o = b;
    } else if (b == x) {
        *o = a;
        r = r <= 2 ? r + 2 : r - 2;
    } else {
        return 0;
    }
    if (!taken)
        r = 5 - r;
    return r;
}

/* x + c does not wrap, given what ivw_rel said of x */
static int ivw_fits(int rel, u32 o, i64 c)
{
    u64 k;
    int konst = ir_is_const(f, o, &k);
    i64 kv = (i64)(i32)(u32)k;
    if (c > 0) {
        if (rel == 1)
            return konst ? kv - 1 + c <= 0x7fffffffL : c == 1;
        return rel == 2 && konst && kv + c <= 0x7fffffffL;
    }
    if (rel == 3)
        return konst ? kv + 1 + c >= -0x7fffffffL - 1 : c == -1;
    return rel == 4 && konst && kv + c >= -0x7fffffffL - 1;
}

/* ---- a sign extension carried through sums and products that did not wrap ----
   (long)((j * 256 + k) * 16), an index worked out in ints: where the program added and multiplied ints (IF_NSW, the
   instructions standing where it did) nothing wrapped, so the extension of the result is the same sums and products
   of the extended operands, in 64 bits. With a counter that iv_widen makes 64 bits wide among them the extension
   of the counter is gone and what is left is linear in it (iv_reduce: a counter of its own). The copy of a block
   with such indices (ultra's gemm_task: pb + (jj * KC + k) * 16) was 14 instructions a vector, now 5.
   ivw_tree: is e such an expression, with a counter in it (*has)? role: iv_widen's (0: not a counter's value).
   Only sums and products used once (ivw_uses): one used as an int too would be worked out twice, in 32 bits and in
   64 (bounds tests on z + a, y + b beside the index made of them: 3% more instructions, not fewer).
   MCC_NOIVWTREE: off. */
#define IVW_DEPTH 5
static u32 *ivw_uses;
static int ivw_tree(u32 e, const u32 *role, u32 nins0, const u8 *live, int depth, int *has)
{
    Ins *i;
    u64 c;
    e = ir_resolve(f, e);
    i = &f->ins[e];
    if (i->ty != IT_I32)
        return 0;
    if (e < nins0 && role[e]) {
        if (!live[role[e] / 2 - 1])
            return 0;
        *has = 1;
        return 1;
    }
    if (ir_is_const(f, e, &c))
        return 1;
    if (depth < IVW_DEPTH && i->blk && (i->flags & IF_NSW) && !opt_wrapv && e < nins0 && ivw_uses[e] == 1 &&
        (i->op == OP_ADD || i->op == OP_SUB || i->op == OP_MUL || (i->op == OP_SHL && ir_is_const(f, ir_resolve(f, i->b), &c) && c < 31))) {
        int ha = 0, hb = 0;
        if (!ivw_tree(i->a, role, nins0, live, depth + 1, &ha))
            return 0;
        if (i->op != OP_SHL && !ivw_tree(i->b, role, nins0, live, depth + 1, &hb))
            return 0;
        if (ha || hb) {
            *has = 1;
            return 1;
        }
    }
    return i->blk != 0; /* any other int: extended as it is */
}

/* the counters the tree e is widened for: tuse[k]++ */
static void ivw_mark(u32 e, const u32 *role, u32 nins0, const u8 *live, u32 *tuse, int depth)
{
    Ins *i;
    u64 c;
    int has = 0;
    e = ir_resolve(f, e);
    if (e < nins0 && role[e] && live[role[e] / 2 - 1]) {
        tuse[role[e] / 2 - 1]++;
        return;
    }
    i = &f->ins[e];
    if (ir_is_const(f, e, &c) || !(depth < IVW_DEPTH && i->blk && (i->flags & IF_NSW) && !opt_wrapv && e < nins0 && ivw_uses[e] == 1 &&
        (i->op == OP_ADD || i->op == OP_SUB || i->op == OP_MUL || (i->op == OP_SHL && ir_is_const(f, ir_resolve(f, i->b), &c) && c < 31)) &&
        ivw_tree(e, role, nins0, live, depth, &has) && has))
        return;
    ivw_mark(i->a, role, nins0, live, tuse, depth + 1);
    if (i->op != OP_SHL)
        ivw_mark(i->b, role, nins0, live, tuse, depth + 1);
}

/* (the extensions made of values that are no counters, so that each is made once) */
#define IVW_LEAVES 64
static u32 ivw_leaf[IVW_LEAVES], ivw_leafx[IVW_LEAVES], ivw_nleaf;

/* the 64-bit value of the tree e, its new instructions put in front of pos; wide[r]: the 64-bit value of role r */
static u32 ivw_build(u32 e, const u32 *role, u32 nins0, const u8 *live, const u32 *wide, u32 pos, int depth)
{
    Ins *i;
    u64 c;
    u32 a, b, n;
    int has = 0;
    e = ir_resolve(f, e);
    if (e < nins0 && role[e] && live[role[e] / 2 - 1])
        return wide[role[e]];
    if (ir_is_const(f, e, &c))
        return ir_const(f, IT_I64, (u64)(i64)(i32)(u32)c);
    i = &f->ins[e];
    if (depth < IVW_DEPTH && i->blk && (i->flags & IF_NSW) && !opt_wrapv && e < nins0 && ivw_uses[e] == 1 &&
        (i->op == OP_ADD || i->op == OP_SUB || i->op == OP_MUL || (i->op == OP_SHL && ir_is_const(f, ir_resolve(f, i->b), &c) && c < 31)) &&
        ivw_tree(e, role, nins0, live, depth, &has) && has) {
        int op = i->op;
        u32 ea = i->a, eb = i->b;
        a = ivw_build(ea, role, nins0, live, wide, pos, depth + 1);
        b = op == OP_SHL ? ir_const(f, IT_I64, c) : ivw_build(eb, role, nins0, live, wide, pos, depth + 1);
        n = ir_raw(f, op, IT_I64, a, b);
        ir_insert_before(f, pos, n);
        return n;
    }
    /* a value of its own: extended where it is made (in front of the loop, if it is made there), once */
    for (a = 0; a < ivw_nleaf; a++)
        if (ivw_leaf[a] == e)
            return ivw_leafx[a];
    n = ir_raw(f, OP_SEXT32, IT_I64, e, 0);
    i = &f->ins[e];
    b = i->op == OP_PHI ? f->blk[i->blk].first : i->next;
    while (b && f->ins[b].op == OP_PARAM)
        b = f->ins[b].next; /* (the parameters stay together) */
    if (b)
        ir_insert_before(f, b, n);
    else
        ir_append(f, i->blk, n);
    if (ivw_nleaf < IVW_LEAVES) {
        ivw_leaf[ivw_nleaf] = e;
        ivw_leafx[ivw_nleaf++] = n;
    }
    return n;
}

static void iv_widen(Func *fn)
{
    static int off = -1, log, nonsw, notree;
    struct Cand {
        u32 h, phi, next, pre, lat, uses, w, wn, li; /* li: which of the header's predecessors is the way back */
        i64 c;
        int nonneg;
    } cand[IVW_MAX];
    u32 nc = 0, k, b, v, nx, *role, *hit, *hitk, *hitr, nhit = 0, nins0, done = 0;
    u32 tuse[IVW_MAX], wide[2 * IVW_MAX + 4];
    u8 live[IVW_MAX];
    if (off < 0) {
        off = getenv("MCC_NOIVWIDEN") != 0;
        log = getenv("MCC_IVWLOG") != 0;
        nonsw = getenv("MCC_NONSWIV") != 0;
        notree = getenv("MCC_NOIVWTREE") != 0;
    }
    if (off || fn->nins > 400000)
        return;
    /* (debugging: MCC_IVWSKIP: not in the functions named; MCC_IVWONLY: in those alone) */
    if (fn->name && getenv("MCC_IVWSKIP") && strstr(getenv("MCC_IVWSKIP"), fn->name))
        return;
    if (getenv("MCC_IVWONLY") && !(fn->name && strstr(getenv("MCC_IVWONLY"), fn->name)))
        return;
    f = fn;
    compute_dom();
    for (k = 0; k < nrpo && nc < IVW_MAX; k++) {
        u32 h = rpo[k], pi, li, pre, lat, pj, nback = 0;
        Block *hb = &f->blk[h];
        /* one way back, and one way in or several (the loop left over after a vector loop is entered from before
           that and from after it) */
        if (hb->npreds < 2 || hb->npreds > 6)
            continue;
        for (pj = 0, li = 0; pj < hb->npreds; pj++) {
            if (rpo_num[hb->preds[pj]] == 0xffffffffU)
                break;
            if (dominates(h, hb->preds[pj]))
                li = pj, nback++;
        }
        if (pj < hb->npreds || nback != 1)
            continue;
        pi = li ? 0 : 1; /* (the one way in, where there is one) */
        pre = hb->preds[pi];
        lat = hb->preds[li];
        for (v = hb->phis; v && nc < IVW_MAX; v = f->ins[v].next) {
            Ins *i = &f->ins[v], *ni;
            u32 init, next, o = 0, x, g, steps;
            u64 cv, iv;
            i64 c;
            int ok = 0, rel, nonneg;
            if (i->ty != IT_I32 || i->b != hb->npreds)
                continue;
            init = ir_resolve(f, f->xargs[i->a + pi]);
            next = ir_resolve(f, f->xargs[i->a + li]);
            ni = &f->ins[next];
            if (ni->op != OP_ADD || ni->ty != IT_I32 || !ni->blk)
                continue;
            x = ir_resolve(f, ni->a) == v ? ir_resolve(f, ni->b) : ir_resolve(f, ni->b) == v ? ir_resolve(f, ni->a) : 0;
            if (!x || !ir_is_const(f, x, &cv) || !(u32)cv)
                continue;
            c = (i64)(i32)(u32)cv;
            /* the way back taken only while next is bounded, and the first value bounded too */
            if (f->blk[lat].term == TERM_BR && f->blk[lat].succ[0] != f->blk[lat].succ[1]) {
                rel = ivw_rel(ir_resolve(f, f->blk[lat].arg), f->blk[lat].succ[0] == h, next, &o);
                if (rel && ivw_fits(rel, o, c)) {
                    for (pj = 0, ok = 1; pj < hb->npreds && ok; pj++) {
                        u32 in = ir_resolve(f, f->xargs[i->a + pj]);
                        if (pj == li)
                            continue;
                        if (ir_is_const(f, in, &iv)) {
                            i64 s = (i64)(i32)(u32)iv + c;
                            ok = s <= 0x7fffffffL && s >= -0x7fffffffL - 1;
                        } else if (ir_umax32(f, in) < 0x80000000UL) {
                            ok = c < 0 || ir_umax32(f, in) + (u64)c <= 0x7fffffffUL;
                        } else {
                            ok = 0;
                        }
                    }
                    for (g = pre, steps = 0; !ok && hb->npreds == 2 && steps < 6 && f->blk[g].npreds == 1; steps++) {
                        u32 q = f->blk[g].preds[0];
                        Block *qb = &f->blk[q];
                        if (qb->term == TERM_BR && qb->succ[0] != qb->succ[1]) {
                            rel = ivw_rel(ir_resolve(f, qb->arg), qb->succ[0] == g, init, &o);
                            if (rel && ivw_fits(rel, o, c))
                                ok = 1;
                        }
                        g = q;
                    }
                }
            }
            /* or the header leaves unless the counter is bounded, and next is made past that test */
            if (!ok && hb->term == TERM_BR && hb->succ[0] != hb->succ[1]) {
                u32 sk;
                for (sk = 0; sk < 2 && !ok; sk++) {
                    u32 sb = hb->succ[sk];
                    if (f->blk[sb].npreds != 1 || rpo_num[sb] == 0xffffffffU || !dominates(sb, ni->blk))
                        continue;
                    rel = ivw_rel(ir_resolve(f, hb->arg), sk == 0, v, &o);
                    ok = rel && ivw_fits(rel, o, c);
                }
            }
            /* or the program added there itself, as ints (IF_NSW): the sum did not wrap. MCC_NONSWIV: not looked at */
            if (!ok && (ni->flags & IF_NSW) && !opt_wrapv && !nonsw)
                ok = 1;
            if (log && !ok)
                fprintf(stderr, "ivwiden: %s block %lu not bounded (next op flags %d)\n", f->name, (unsigned long)h, ni->flags);
            if (!ok)
                continue;
            nonneg = c > 0;
            for (pj = 0; pj < hb->npreds && nonneg; pj++) {
                u32 in = ir_resolve(f, f->xargs[i->a + pj]);
                if (pj != li)
                    nonneg = ir_is_const(f, in, &iv) ? !((u32)iv >> 31) : ir_umax32(f, in) < 0x80000000UL;
            }
            cand[nc].li = li;
            cand[nc].h = h;
            cand[nc].phi = v;
            cand[nc].next = next;
            cand[nc].pre = pre;
            cand[nc].lat = hb->npreds == 2 ? pi : 0xffffffffU; /* (the index of the one entry among the header's predecessors) */
            cand[nc].uses = 0;
            cand[nc].c = c;
            cand[nc].nonneg = nonneg;
            nc++;
        }
    }
    if (!nc)
        return;
    nins0 = f->nins;
    role = (u32 *)xmalloc(nins0 * 4 * sizeof(u32));
    hit = role + nins0;
    hitk = hit + nins0;
    hitr = hitk + nins0;
    memset(role, 0, nins0 * sizeof(u32));
    for (k = 0; k < nc; k++) {
        if (role[cand[k].phi] || role[cand[k].next])
            cand[k].h = 0; /* (a value that is the next of two counters: left alone) */
        else
            role[cand[k].phi] = 2 * k + 2, role[cand[k].next] = 2 * k + 3;
    }
    for (k = 0; k < nc; k++) {
        live[k] = cand[k].h != 0;
        tuse[k] = 0;
    }
    ivw_nleaf = 0;
    ivw_uses = count_uses(&nx);
    for (b = 1; b < f->nblk; b++) {
        if (f->blk[b].term == TERM_NONE)
            continue;
        for (v = f->blk[b].first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            u32 a;
            if (i->op != OP_SEXT32 && i->op != OP_ZEXT32)
                continue;
            a = ir_resolve(f, i->a);
            hitk[nhit] = 0;
            if (a < nins0 && !role[a] && i->op == OP_SEXT32 && f->ins[a].op == OP_ADD && f->ins[a].ty == IT_I32) {
                /* (long)(i - k): a counter that goes up from a first value not below k - INT_MIN stays above it */
                u32 x = ir_resolve(f, f->ins[a].a);
                u64 kv, iv;
                struct Cand *cd;
                if (x < nins0 && role[x] && ir_is_const(f, ir_resolve(f, f->ins[a].b), &kv) && ((u32)kv >> 31) &&
                    (cd = &cand[role[x] / 2 - 1])->h && cd->c >= 0 &&
                    (cd->nonneg || (cd->lat != 0xffffffffU && ir_is_const(f, ir_resolve(f, f->xargs[f->ins[cd->phi].a + cd->lat]), &iv) &&
                                    (i64)(i32)(u32)iv + (i64)(i32)(u32)kv >= -0x7fffffffL - 1))) {
                    hitk[nhit] = (u32)kv;
                    a = x;
                } else if (notree) {
                    continue;
                }
            }
            if (!notree && i->op == OP_SEXT32 && !hitk[nhit] && a < nins0 && !role[a]) {
                /* (long)(an int expression with a counter in it) */
                int has = 0;
                if (ivw_tree(a, role, nins0, live, 0, &has) && has) {
                    ivw_mark(a, role, nins0, live, tuse, 0);
                    hitr[nhit] = 0xffffffffU;
                    hit[nhit++] = v;
                }
                continue;
            }
            if (a >= nins0 || !role[a] || !cand[role[a] / 2 - 1].h || (i->op == OP_ZEXT32 && !cand[role[a] / 2 - 1].nonneg))
                continue;
            hitr[nhit] = role[a];
            cand[role[a] / 2 - 1].uses++;
            hit[nhit++] = v;
        }
    }
    for (k = 0; k < nc; k++)
        cand[k].uses += tuse[k];
    for (k = 0; k < nc; k++) {
        u32 h = cand[k].h, w, wn, s, t, tn, init, pj;
        u64 iv;
        live[k] = 0;
        if (!h || !cand[k].uses)
            continue;
        if (getenv("MCC_IVWMAX")) { /* (debugging: the first so many only) */
            static int nth;
            if (nth++ >= atoi(getenv("MCC_IVWMAX"))) {
                cand[k].uses = 0;
                continue;
            }
        }
        w = ir_phi(f, h, IT_I64);
        wn = ir_raw(f, OP_ADD, IT_I64, w, ir_const(f, IT_I64, (u64)cand[k].c));
        ir_insert_before(f, cand[k].next, wn);
        for (pj = 0; pj < f->blk[h].npreds; pj++) {
            if (pj == cand[k].li) {
                f->xargs[f->ins[w].a + pj] = wn;
                continue;
            }
            init = ir_resolve(f, f->xargs[f->ins[cand[k].phi].a + pj]);
            if (ir_is_const(f, init, &iv)) {
                s = ir_const(f, IT_I64, (u64)(i64)(i32)(u32)iv);
            } else {
                s = ir_raw(f, OP_SEXT32, IT_I64, init, 0);
                ir_append(f, f->blk[h].preds[pj], s);
            }
            f->xargs[f->ins[w].a + pj] = s;
        }
        tn = ir_raw(f, OP_TRUNC, IT_I32, wn, 0);
        ir_insert_before(f, cand[k].next, tn);
        t = ir_raw(f, OP_TRUNC, IT_I32, w, 0);
        if (f->blk[h].first)
            ir_insert_before(f, f->blk[h].first, t);
        else
            ir_append(f, h, t);
        cand[k].w = w;
        cand[k].wn = wn;
        live[k] = 1;
        wide[2 * k + 2] = w;
        wide[2 * k + 3] = wn;
        cand[k].pre = t;  /* (from here on: the two low halves) */
        cand[k].lat = tn;
        done++;
        if (log)
            fprintf(stderr, "ivwiden: %s block %u step %ld, %u widenings\n", f->name ? f->name : "?", h, (long)cand[k].c,
                    cand[k].uses);
    }
    for (k = 0; k < nhit; k++) {
        u32 r = hitr[k], with;
        if (r == 0xffffffffU) {
            int has = 0;
            u32 e = ir_resolve(f, f->ins[hit[k]].a);
            if (ivw_tree(e, role, nins0, live, 0, &has) && has)
                ir_replace(f, hit[k], ivw_build(e, role, nins0, live, wide, hit[k], 0));
            continue;
        }
        if (!cand[r / 2 - 1].uses)
            continue;
        with = r & 1 ? cand[r / 2 - 1].wn : cand[r / 2 - 1].w;
        if (hitk[k]) {
            with = ir_raw(f, OP_ADD, IT_I64, with, ir_const(f, IT_I64, (u64)(i64)(i32)hitk[k]));
            ir_insert_before(f, hit[k], with);
        }
        ir_replace(f, hit[k], with);
    }
    for (k = 0; k < nc; k++) {
        if (!cand[k].h || !cand[k].uses)
            continue;
        ir_replace(f, cand[k].next, cand[k].lat);
        nx = cand[k].phi;
        unlink_phi(cand[k].h, nx, cand[k].pre);
    }
    free(role);
    free(ivw_uses);
    if (done) {
        ir_resolve_all(f);
        opt_dce(f);
    }
}

/* x86-64 host, after iv_widen: strength reduction. In a loop with a 64-bit counter p (p, p + c, ...), a value made
   from p by additions, subtractions, constant shifts and constant products with values fixed for the loop is
   K * p + B; where K is not a scale the selector folds into an address (+-1, 2, 4, 8), the loop's uses of it take a
   counter of its own instead: worked out once in front of the loop (the same instructions, the first p in place of p)
   and advanced by K * c each time round. Exact, as all of it is arithmetic mod 2^64. matmul's b[k][j] was
   k * 960 (shl, sub, shl, add) every trip. MCC_NOIVSR: off. */
#define SR_MAX 4
static u8 *sr_in;     /* block in the loop */
static u8 *sr_lin;    /* value linear in the counter */
static i64 *sr_k;     /* its factor */
static u32 *sr_clone; /* its copy in front of the loop (for the root being done) */
static u32 sr_q[SR_MAX], sr_qst[SR_MAX], sr_nq; /* the counters made so far for this loop and their first values */
#define SR_RMAX 8
static u32 sr_rn[SR_RMAX], sr_rst[SR_RMAX], sr_nr; /* the sums taken apart so far (B + (p << sh)) and their first values */

static int sr_inv(u32 v)
{
    return !f->ins[v].blk || !sr_in[f->ins[v].blk];
}

static u32 sr_copy(u32 v, u32 p, u32 init, u32 pre, u32 nins0)
{
    Ins *i;
    u32 a, b, n;
    v = ir_resolve(f, v);
    if (v == p)
        return init;
    for (a = 0; a < sr_nq; a++)
        if (v == sr_q[a])
            return sr_qst[a]; /* (an earlier root's counter, which a later root's chain now reads: its first value) */
    /* ... and an earlier sum that was taken apart: what stands for it is made in the loop, and went into the copy
       in front of the loop as it was ("s[t->i0 + k - sl]": the index was taken apart first, the address read it,
       and its fixed part was worked out from the index of the trip before) */
    for (a = 0; a < sr_nr; a++)
        if (v == sr_rn[a])
            return sr_rst[a];
    if (v >= nins0 || sr_inv(v))
        return v;
    if (sr_clone[v])
        return sr_clone[v];
    /* (the copies below add instructions, and the table of them may move: nothing is read through a pointer into
       it from before a copy was made) */
    a = f->ins[v].a;
    b = f->ins[v].b;
    a = sr_copy(a, p, init, pre, nins0);
    b = sr_copy(b, p, init, pre, nins0);
    i = &f->ins[v];
    {
        u32 cur = f->cur;
        f->cur = pre;
        n = ir_ins(f, i->op, i->ty, a, b); /* (folded where it can be: the first p is often 0) */
        f->cur = cur;
    }
    sr_clone[v] = n;
    return n;
}

/* the instructions of the loop that make v from the counter (at most 8 counted) */
static u32 sr_cost(u32 v, u32 p, u32 nins0, int depth)
{
    Ins *i;
    u32 n;
    v = ir_resolve(f, v);
    if (v == p || v >= nins0 || sr_inv(v) || depth > 8)
        return 0;
    i = &f->ins[v];
    n = 1 + sr_cost(i->a, p, nins0, depth + 1);
    if (i->op == OP_ADD || i->op == OP_SUB)
        n += sr_cost(i->b, p, nins0, depth + 1);
    return n;
}

/* the values fixed for the loop, constants apart, among what v is made of (v linear in the counter p). With one,
   v is fixed + (p + c << n) + c2, which an address takes whole; with two the sum of them is made every trip */
static u32 sr_fixed(u32 v, u32 p, u32 nins0, int depth)
{
    Ins *i;
    u32 n;
    u64 c;
    v = ir_resolve(f, v);
    if (v == p || ir_is_const(f, v, &c))
        return 0;
    if (v >= nins0 || sr_inv(v) || depth > 8)
        return 1;
    i = &f->ins[v];
    n = sr_fixed(i->a, p, nins0, depth + 1);
    if (i->op == OP_ADD || i->op == OP_SUB)
        n += sr_fixed(i->b, p, nins0, depth + 1);
    return n;
}

/* the loop's uses of R take q */
static void sr_subst(u32 R, u32 q, u32 nins0)
{
    u32 j, b, v;
    for (j = 0; j < nrpo; j++) {
        b = rpo[j];
        if (!sr_in[b])
            continue;
        for (v = f->blk[b].first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            u32 *ops, nops, o;
            if (v >= nins0)
                continue;
            IR_OPS(f, i, ops, nops);
            for (o = 0; o < nops; o++)
                if (ir_resolve(f, ops[o]) == R)
                    ops[o] = q;
        }
        for (v = f->blk[b].phis; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            u32 o;
            if (v >= nins0 || v == q)
                continue;
            for (o = 0; o < i->b; o++)
                if (ir_resolve(f, f->xargs[i->a + o]) == R)
                    f->xargs[i->a + o] = q;
        }
    }
}

static void iv_reduce(Func *fn)
{
    static int off = -1, log, noreas;
    u32 k, h, nins0, done = 0;
    if (off < 0) {
        noreas = getenv("MCC_NOIVREAS") != 0;
        off = getenv("MCC_NOIVSR") != 0;
        log = getenv("MCC_IVSRLOG") != 0;
    }
    if (off || fn->nins > 400000)
        return;
    f = fn;
    compute_dom();
    nins0 = f->nins;
    sr_in = (u8 *)xmalloc(f->nblk + nins0);
    sr_lin = sr_in + f->nblk;
    sr_k = (i64 *)xmalloc(nins0 * sizeof(i64));
    sr_clone = (u32 *)xmalloc(nins0 * sizeof(u32));
    for (k = 0; k < nrpo; k++) {
        u32 pi, li, pre, lat, ph, *stack, sp = 0, b, v, j, nroot = 0, roots[SR_MAX];
        Block *hb;
        h = rpo[k];
        hb = &f->blk[h];
        if (hb->npreds != 2 || rpo_num[hb->preds[0]] == 0xffffffffU || rpo_num[hb->preds[1]] == 0xffffffffU)
            continue;
        li = dominates(h, hb->preds[0]) ? 0 : 1;
        pi = 1 - li;
        lat = hb->preds[li];
        pre = hb->preds[pi];
        if (!dominates(h, lat) || dominates(h, pre))
            continue;
        /* the loop: what reaches the way back without passing h */
        memset(sr_in, 0, f->nblk);
        sr_in[h] = 1;
        stack = (u32 *)xmalloc(f->nblk * sizeof(u32));
        if (!sr_in[lat])
            sr_in[lat] = 1, stack[sp++] = lat;
        while (sp) {
            b = stack[--sp];
            for (j = 0; j < f->blk[b].npreds; j++) {
                u32 q = f->blk[b].preds[j];
                if (!sr_in[q] && rpo_num[q] != 0xffffffffU)
                    sr_in[q] = 1, stack[sp++] = q;
            }
        }
        free(stack);
        sr_nq = sr_nr = 0;
        for (ph = hb->phis; ph && nroot < SR_MAX; ph = f->ins[ph].next) {
            Ins *pi_ = &f->ins[ph], *ni;
            u32 next, init, x, r, r0 = nroot, rr[SR_RMAX], nrr = 0;
            u64 cv;
            i64 c;
            if (pi_->ty != IT_I64 || pi_->b != 2)
                continue;
            next = ir_resolve(f, f->xargs[pi_->a + li]);
            init = ir_resolve(f, f->xargs[pi_->a + pi]);
            ni = &f->ins[next];
            if (next >= nins0 || ni->op != OP_ADD || ni->ty != IT_I64 || !ni->blk || !sr_in[ni->blk])
                continue;
            x = ir_resolve(f, ni->a) == ph ? ir_resolve(f, ni->b) : ir_resolve(f, ni->b) == ph ? ir_resolve(f, ni->a) : 0;
            if (!x || !ir_is_const(f, x, &cv) || !cv)
                continue;
            c = (i64)cv;
            /* the linear values, in order (an operand is made before its use, except through phis) */
            memset(sr_lin, 0, nins0);
            sr_lin[ph] = 1;
            sr_k[ph] = 1;
            for (j = 0; j < nrpo; j++) {
                b = rpo[j];
                if (!sr_in[b])
                    continue;
                for (v = f->blk[b].first; v; v = f->ins[v].next) {
                    Ins *i = &f->ins[v];
                    u32 a, bb;
                    u64 kc;
                    if (v >= nins0 || i->ty != IT_I64)
                        continue;
                    if (i->op == OP_ADD || i->op == OP_SUB) {
                        a = ir_resolve(f, i->a);
                        bb = ir_resolve(f, i->b);
                        if (a >= nins0 || bb >= nins0 || (!sr_lin[a] && !sr_inv(a)) || (!sr_lin[bb] && !sr_inv(bb)) ||
                            (!sr_lin[a] && !sr_lin[bb]))
                            continue;
                        sr_k[v] = (i64)((u64)(sr_lin[a] ? sr_k[a] : 0) +
                                        (i->op == OP_ADD ? 1 : (u64)-1) * (u64)(sr_lin[bb] ? sr_k[bb] : 0));
                        sr_lin[v] = 1;
                    } else if ((i->op == OP_SHL || i->op == OP_MUL) && (a = ir_resolve(f, i->a)) < nins0 && sr_lin[a] &&
                               ir_is_const(f, ir_resolve(f, i->b), &kc) && (i->op == OP_MUL || kc < 64)) {
                        sr_k[v] = (i64)(i->op == OP_SHL ? (u64)sr_k[a] << kc : (u64)sr_k[a] * kc);
                        sr_lin[v] = 1;
                    }
                }
            }
            /* the roots: linear values with a factor no address takes, used in the loop by what is not linear */
            for (j = 0; j < nrpo && nroot < SR_MAX; j++) {
                b = rpo[j];
                if (!sr_in[b])
                    continue;
                for (v = f->blk[b].first; v && nroot < SR_MAX; v = f->ins[v].next) {
                    Ins *i = &f->ins[v];
                    u32 *ops, nops, o;
                    if (v >= nins0 || sr_lin[v] || i->op == OP_PHI)
                        continue;
                    IR_OPS(f, i, ops, nops);
                    for (o = 0; o < nops && nroot < SR_MAX; o++) {
                        u32 q = ir_resolve(f, ops[o]), z;
                        u64 kk;
                        if (q >= nins0 || !sr_lin[q] || q == ph || q == next)
                            continue;
                        /* (x + 4, x + 8, ...: the fields of one record) x is the root, and the additions stay */
                        while (f->ins[q].op == OP_ADD) {
                            u32 a0 = ir_resolve(f, f->ins[q].a), b0 = ir_resolve(f, f->ins[q].b), o2;
                            u64 kc;
                            if (ir_is_const(f, b0, &kc))
                                o2 = a0;
                            else if (ir_is_const(f, a0, &kc))
                                o2 = b0;
                            else
                                break;
                            if (o2 >= nins0 || !sr_lin[o2] || o2 == ph || o2 == next)
                                break;
                            q = o2;
                        }
                        kk = (u64)sr_k[q];
                        if ((i64)kk < 0)
                            kk = (u64)0 - kk; /* (b - p * 4 is a subtraction and an address: queens' diagonals) */
                        if (!kk || kk == 1 || kk == 2 || kk == 4 || kk == 8) {
                            /* a factor an address takes, but more than the address's own sum made of it each trip:
                               G[i * n + j] is G + ((i * n + j) << 2), an addition every j. (G + (i * n << 2)) is
                               fixed for the loop: worked out in front of it, and the load is at that + (j << 2) */
                            if (!noreas && sr_k[q] > 0 && nrr < SR_RMAX && sr_cost(q, ph, nins0, 0) >= 2 && sr_fixed(q, ph, nins0, 0) >= 2) {
                                for (z = 0; z < nrr && rr[z] != q; z++)
                                    ;
                                if (z == nrr)
                                    rr[nrr++] = q;
                            }
                            continue;
                        }
                        if (f->ins[q].op != OP_MUL && sr_cost(q, ph, nins0, 0) < 2)
                            continue; /* (one shift for one addition and a register) */
                        for (z = 0; z < nroot && roots[z] != q; z++)
                            ;
                        if (z == nroot)
                            roots[nroot++] = q;
                    }
                }
            }
            for (r = r0; r < nroot; r++) { /* (this counter's roots: an earlier counter's were done with it) */
                u32 R = roots[r], q, qn, st, args[2];
                memset(sr_clone, 0, nins0 * sizeof(u32));
                st = sr_copy(R, ph, init, pre, nins0);
                q = ir_phi(f, h, IT_I64);
                qn = ir_raw(f, OP_ADD, IT_I64, q, ir_const(f, IT_I64, (u64)sr_k[R] * (u64)c));
                ir_append(f, lat, qn);
                args[pi] = st;
                args[li] = qn;
                ir_phi_set_args(f, q, args, 2);
                sr_q[sr_nq] = q;
                sr_qst[sr_nq++] = st;
                sr_subst(R, q, nins0); /* (q is R's value wherever the loop is) */
                done++;
                if (log)
                    fprintf(stderr, "ivsr: %s block %u: factor %ld step %ld\n", f->name ? f->name : "?", h,
                            (long)sr_k[R], (long)c);
            }
            for (r = 0; r < nrr; r++) {
                /* R = B + (p << sh): B from R's first value (the same instructions, the first p in place of p) */
                u32 R = rr[r], st, bq, x2, n, cur, sh = sr_k[R] == 1 ? 0 : sr_k[R] == 2 ? 1 : sr_k[R] == 4 ? 2 : 3;
                memset(sr_clone, 0, nins0 * sizeof(u32));
                st = sr_copy(R, ph, init, pre, nins0);
                cur = f->cur;
                f->cur = pre;
                bq = ir_ins(f, OP_SUB, IT_I64, st, sh ? ir_ins(f, OP_SHL, IT_I64, init, ir_const(f, IT_I64, sh)) : init);
                f->cur = cur;
                x2 = ph;
                if (sh) {
                    x2 = ir_raw(f, OP_SHL, IT_I64, ph, ir_const(f, IT_I64, sh));
                    if (f->blk[h].first)
                        ir_insert_before(f, f->blk[h].first, x2);
                    else
                        ir_append(f, h, x2);
                }
                n = ir_raw(f, OP_ADD, IT_I64, bq, x2);
                if (sh && f->ins[x2].next)
                    ir_insert_before(f, f->ins[x2].next, n);
                else if (sh)
                    ir_append(f, h, n);
                else if (f->blk[h].first)
                    ir_insert_before(f, f->blk[h].first, n);
                else
                    ir_append(f, h, n);
                sr_subst(R, n, nins0);
                if (sr_nr < SR_RMAX)
                    sr_rn[sr_nr] = n, sr_rst[sr_nr++] = st;
                done++;
                if (log)
                    fprintf(stderr, "ivsr: %s block %u: factor %ld taken out of a sum\n", f->name ? f->name : "?", h, (long)sr_k[R]);
            }
            sr_k[0] = 0;
        }
    }
    free(sr_in);
    free(sr_k);
    free(sr_clone);
    if (done) {
        ir_resolve_all(f);
        opt_dce(f);
    }
}

/* x86-64 host, last before selection: the address of a load or store that is a sum with constants in several
   places is put together again as ((the terms) + one constant) + the index, the shape the selector takes as
   base + index * scale + displacement. A constant inside a product counts ((x + k) * c is x * c + k * c, also
   under a widening when x is known small enough for x + k not to wrap). &p->models[5 + ctx].dt[st] in ufsm's
   volcomp decoder was add 5, imul, add p, add 258 once per symbol: now imul, add p, the rest in the address.
   Only sums whose inner nodes have no other use, and only when at least one addition goes away: every other
   address keeps its shape. MCC_NOADDRSHAPE: off. */
#define AS_MAX 6
static u32 as_leaf[AS_MAX], as_n, as_consts, as_bad;
static u64 as_k;
static u32 *as_uses, as_nuses;

/* a node of the sum that only this sum uses, in the root's block (what was moved out of a loop stays out) */
static int as_inner(u32 v, u32 blk)
{
    return v < as_nuses && as_uses[v] == 1 && f->ins[v].blk == blk;
}

static void as_collect(u32 v, u32 root, int depth)
{
    Ins *i = &f->ins[v];
    u64 c;
    if (as_bad)
        return;
    if (ir_is_const(f, v, &c)) {
        as_k += c;
        as_consts++;
        return;
    }
    if (i->op == OP_ADD && i->ty == IT_I64 && depth < 8 && (v == root || as_inner(v, f->ins[root].blk))) {
        u32 a = i->a, b = i->b;
        as_collect(a, root, depth + 1);
        as_collect(b, root, depth + 1);
        return;
    }
    if (as_n == AS_MAX) {
        as_bad = 1;
        return;
    }
    as_leaf[as_n++] = v;
}

/* The leaf v as c * (x + k), k a constant that can leave it: x, c (shift: as a shift count, or -1), k * c, and
   whether x is widened from 32 bits; 0 if v is not of that form. */
static int as_scaled(u32 v, u32 blk, u32 *x, u64 *mul, int *shift, u64 *kc, int *widen)
{
    Ins *i = &f->ins[v], *xi;
    u64 c = 1, k;
    u32 in = v;
    *shift = -1;
    *widen = 0;
    if (!as_inner(v, blk) || i->ty != IT_I64)
        return 0;
    if ((i->op == OP_MUL || i->op == OP_SHL) && ir_is_const(f, i->b, &c)) {
        if (i->op == OP_SHL) {
            if (c > 31)
                return 0;
            *shift = (int)c;
            c = (u64)1 << c;
        }
        in = i->a;
        if (!as_inner(in, blk))
            return 0;
    }
    xi = &f->ins[in];
    if (xi->op == OP_ZEXT32) {
        u32 y = xi->a;
        Ins *yi = &f->ins[y];
        if (!as_inner(y, blk) || yi->op != OP_ADD || yi->ty != IT_I32 || !ir_is_const(f, yi->b, &k))
            return 0;
        k &= 0xffffffffUL;
        if (ir_umax32(f, yi->a) >= 0x80000000UL || k >= 0x80000000UL)
            return 0; /* (the 32-bit sum may wrap) */
        *widen = 1;
        *x = yi->a;
    } else if (xi->op == OP_ADD && xi->ty == IT_I64 && in != v && ir_is_const(f, xi->b, &k)) {
        *x = xi->a;
    } else {
        return 0;
    }
    *mul = c;
    *kc = k * c;
    return 1;
}

static void addr_shape(Func *fn)
{
    static int off = -1;
    u32 b, v, k, changed = 0, nroot;
    u8 *root;
    if (off < 0)
        off = getenv("MCC_NOADDRSHAPE") != 0;
    if (off || fn->nins > 400000)
        return;
    f = fn;
    as_uses = count_uses(&as_nuses);
    /* the sums to look at: the addresses of loads and stores, and what such an address adds a constant to (the
       element whose fields are read one by one) */
    nroot = f->nins;
    root = (u8 *)xmalloc(nroot);
    memset(root, 0, nroot);
    for (b = 1; b < f->nblk; b++) {
        if (f->blk[b].term == TERM_NONE)
            continue;
        for (v = f->blk[b].first; v; v = f->ins[v].next) {
            u32 r;
            u64 c;
            if (f->ins[v].op != OP_LOAD && f->ins[v].op != OP_STORE)
                continue;
            r = f->ins[v].a;
            if (f->ins[r].op != OP_ADD || f->ins[r].ty != IT_I64)
                continue;
            root[r] = 1;
            if (ir_is_const(f, f->ins[r].b, &c) && f->ins[f->ins[r].a].op == OP_ADD && f->ins[f->ins[r].a].ty == IT_I64 &&
                f->ins[r].a < as_nuses && as_uses[f->ins[r].a] > 1)
                root[f->ins[r].a] = 1; /* (used once, it is part of r's sum) */
        }
    }
    for (b = 1; b < f->nblk; b++) {
        if (f->blk[b].term == TERM_NONE)
            continue;
        for (v = f->blk[b].first; v; v = f->ins[v].next) {
            u32 r = v, idx = 0xffffffffU, sum = 0, dist = 0, nu, kk;
            u32 lx[AS_MAX];
            u64 lm[AS_MAX], lk[AS_MAX];
            int lsh[AS_MAX], lw[AS_MAX], ld[AS_MAX];
            if (r >= nroot || !root[r] || f->ins[r].op != OP_ADD || f->ins[r].ty != IT_I64)
                continue;
            as_n = as_consts = as_bad = 0;
            as_k = 0;
            as_collect(r, r, 0);
            if (as_bad || !as_n)
                continue;
            for (k = 0; k < as_n; k++) {
                ld[k] = as_scaled(as_leaf[k], b, &lx[k], &lm[k], &lsh[k], &lk[k], &lw[k]);
                dist += (u32)ld[k];
            }
            /* worth it: constants in two places, or one inside a product */
            if (as_consts + dist < 2 && !dist)
                continue;
            /* the leaves that held a constant, made anew before the root without it */
            for (k = 0; k < as_n; k++) {
                u32 x, t;
                if (!ld[k])
                    continue;
                x = lx[k];
                if (lw[k]) {
                    t = ir_raw(f, OP_ZEXT32, IT_I64, x, 0);
                    ir_insert_before(f, r, t);
                    x = t;
                }
                if (lm[k] != 1) {
                    kk = lsh[k] >= 0 ? ir_const(f, IT_I64, (u64)lsh[k]) : ir_const(f, IT_I64, lm[k]);
                    t = ir_raw(f, lsh[k] >= 0 ? OP_SHL : OP_MUL, IT_I64, x, kk);
                    ir_insert_before(f, r, t);
                    x = t;
                }
                as_leaf[k] = x;
                as_k += lk[k];
            }
            /* the index: a leaf shifted by 1..3 if there is one, else the last of several */
            for (k = 0; k < as_n; k++) {
                Ins *li = &f->ins[as_leaf[k]];
                u64 sh;
                if (li->op == OP_SHL && ir_is_const(f, li->b, &sh) && sh >= 1 && sh <= 3)
                    idx = k;
            }
            if (idx == 0xffffffffU && as_n >= 2)
                idx = as_n - 1;
            for (k = 0; k < as_n; k++) {
                if (k == idx)
                    continue;
                if (!sum) {
                    sum = as_leaf[k];
                } else {
                    nu = ir_raw(f, OP_ADD, IT_I64, sum, as_leaf[k]);
                    ir_insert_before(f, r, nu);
                    sum = nu;
                }
            }
            kk = ir_const(f, IT_I64, as_k);
            if (!sum) {
                /* (one leaf) */
                f->ins[r].a = as_leaf[idx];
                f->ins[r].b = kk;
            } else if (idx == 0xffffffffU) {
                f->ins[r].a = sum;
                f->ins[r].b = kk;
            } else {
                if (as_k) {
                    nu = ir_raw(f, OP_ADD, IT_I64, sum, kk);
                    ir_insert_before(f, r, nu);
                    sum = nu;
                }
                f->ins[r].a = sum;
                f->ins[r].b = as_leaf[idx];
            }
            changed = 1;
        }
    }
    free(as_uses);
    free(root);
    as_uses = 0;
    if (changed) {
        /* (what the sums no longer use goes; a sum that came to "+ 0" is its other operand) */
        ir_resolve_all(f);
        gvn();
        ir_resolve_all(f);
        opt_dce(f);
    }
}

/* Device code: a load at a known place of a read-only object of this unit is the constant stored there. A table such as
       __device__ static const float FLW[4][3] = {{0.375f, 0.625f, 0.f}, ...};   ... FLW[RZ0 + dz][k] ...
   read with indices the unroller and the template arguments made constant was read through mcudahw's table of device
   globals and a generic load each time (ufsm's fstem_fwd_k: 78 LD.E and 32 more table reads in its MMA loop; nvcc folds them).
   The object's bytes are those of the unit's read-only section, with no relocation in the bytes read (an address stays a
   load). MCC_NOCLOAD: off. */
/* the sz bytes at address a, if they are bytes of a read-only object of this unit that no relocation touches; else 0 */
static const u8 *const_bytes(u32 a, u32 sz)
{
    u32 k, sym;
    i64 at = 0;
    u64 c, base;
    ObjSym *os;
    a = ir_resolve(f, a);
    for (k = 0; k < 8; k++) { /* (address + constant) chains */
        Ins *ai = &f->ins[a];
        if (ai->op == OP_PIN) { /* (the address kept in a register for a loop that is perhaps no longer one) */
            a = ir_resolve(f, ai->a);
            continue;
        }
        if (ai->op != OP_ADD || ai->ty != IT_I64)
            break;
        if (ir_is_const(f, ir_resolve(f, ai->b), &c))
            a = ir_resolve(f, ai->a);
        else if (ir_is_const(f, ir_resolve(f, ai->a), &c))
            a = ir_resolve(f, ai->b);
        else
            break;
        at += (i64)c;
    }
    if (f->ins[a].op != OP_ADDR)
        return 0;
    sym = f->ins[a].a;
    at += (i64)(i32)f->ins[a].b;
    if (sym >= opt_obj->nsyms)
        return 0;
    os = &opt_obj->syms[sym];
    if (os->sec != SEC_CONST || os->kind == 1 || os->weak || !os->size || at < 0 || (u64)at + sz > os->size)
        return 0;
    base = os->value + (u64)at;
    if (base + sz > opt_obj->sec[SEC_CONST].len)
        return 0;
    for (k = 0; k < opt_obj->nrel[SEC_CONST]; k++) {
        const ObjReloc *r = &opt_obj->rel[SEC_CONST][k];
        if (r->off + 8 > base && r->off < base + sz)
            return 0;
    }
    return opt_obj->sec[SEC_CONST].p + base;
}

#define CLOAD_COPY 64 /* a copy of so many bytes of a constant object into a local, at most, is made stores of numbers */
static int const_loads(void)
{
    static int off = -1, hoff = -1, nocopy;
    u32 b, v, nx, n = 0;
    if (off < 0) {
        off = getenv("MCC_NOCLOAD") != 0;
        nocopy = getenv("MCC_NOCLOADCOPY") != 0;
    }
    /* x86-64 host too (-O1 and up): `static const cvd NET[44] = {...}`; NET[2].ci is the number, and what is worked
       out from it folds on (a model's shapes kept in one table). MCC_NOHCLOAD: device code only */
    if (hoff < 0)
        hoff = getenv("MCC_NOHCLOAD") != 0;
    if (off || !opt_obj || (!opt_dev_fn && (hoff || opt_cuda || opt_arch != ARCH_X64 || opt_level < 1)))
        return 0;
    for (b = 1; b < f->nblk; b++) {
        for (v = f->blk[b].first; v; v = nx) {
            Ins *i = &f->ins[v];
            u32 sz, k, cv;
            u64 bits = 0;
            const u8 *p;
            nx = i->next;
            if (i->op == OP_MEMCPY && !nocopy && !opt_dev_fn && i->c && i->c <= CLOAD_COPY &&
                f->ins[root_of(ir_resolve(f, i->a), 0)].op == OP_SLOT && (p = const_bytes(i->b, i->c)) != 0) {
                /* `cvd c = NET[2];`, a row handed to a function by value: the local gets the row's numbers (stores
                   that gvn reads back in whatever widths the fields are read, const_forward), not a copy that hides them */
                u32 dst = ir_resolve(f, i->a), left = i->c, at = 0;
                while (left) {
                    u32 w = left >= 8 ? 8 : left >= 4 ? 4 : left >= 2 ? 2 : 1, st, ad;
                    u64 x = 0;
                    for (k = 0; k < w; k++)
                        x |= (u64)p[at + k] << (8 * k);
                    ad = dst;
                    if (at) {
                        ad = ir_raw(f, OP_ADD, IT_I64, dst, ir_const(f, IT_I64, at));
                        ir_insert_before(f, v, ad);
                    }
                    st = ir_raw(f, OP_STORE, IT_VOID, ad, ir_const(f, w == 8 ? IT_I64 : IT_I32, x));
                    f->ins[st].mem = (u8)(w == 8 ? M_64 : w == 4 ? M_32 : w == 2 ? M_16U : M_8U);
                    f->ins[st].flags = IF_PUN;
                    f->ins[st].loc = f->ins[v].loc;
                    ir_insert_before(f, v, st);
                    at += w;
                    left -= w;
                }
                ir_remove(f, v);
                n++;
                continue;
            }
            if (i->op != OP_LOAD || i->mem > M_F64)
                continue;
            sz = M_SIZE(i->mem);
            p = const_bytes(i->a, sz);
            if (!p)
                continue;
            for (k = 0; k < sz; k++)
                bits |= (u64)p[k] << (8 * k);
            cv = load_of_bits(v, bits);
            if (!cv)
                continue;
            ir_replace(f, v, cv);
            n++;
        }
    }
    return n != 0;
}

/* Device code: __builtin_mcuda_device() is 1. The call was left for the back end to answer (a function made for
   both sides is kept once), which wrote "mov 1" and tested it: mcuda_device.h's __ldg, "if (device) return
   __builtin_mcc_ldg(p); return *p;", came out as both loads and a select, the plain one first, and so no ld.global.nc
   where the type was not a vector's (ufsm's ldx of __half: seven in conv1_to_mx_t_k). Known here, once the function is
   in the kernel, the other side goes before anything is merged. MCC_NOISDEV: off. */
static int dev_isdev(void)
{
    u32 v;
    int n = 0;
    if (!opt_dev_fn || !opt_obj || getenv("MCC_NOISDEV"))
        return 0;
    for (v = 1; v < f->nins; v++) {
        Ins *i = &f->ins[v], *c;
        if (i->op != OP_CALL || !i->blk || (i->flags & (IF_ASM | IF_ALLOCA)))
            continue;
        c = &f->ins[ir_resolve(f, i->c)];
        if (c->op == OP_ADDR && c->a < opt_obj->nsyms && opt_obj->syms[c->a].isdev) {
            ir_replace(f, v, ir_const(f, IT_I32, 1));
            n++;
        }
    }
    return n;
}

static void run_passes(Func *fn)
{
    int round;
    f = fn;
    if (opt_level == 0 && !opt_cuda && !opt_dev_fn) {
        /* -O0 (host): as written, the variables in their stack slots (for a debugger), nothing inlined or moved */
        ir_resolve_all(f);
        opt_dce(f);
        return;
    }
    /* x86-64 too: records and arrays of a few scalars, and the locals of memcpy type puns, become values */
    promote_warn = f->nslots; /* (-Wuninitialized: the locals as they were declared, not the pieces split makes) */
    if ((opt_cuda || (opt_arch == ARCH_X64 && opt_level >= 1)) && !opt_nosplit) {
        opt_split(f);
        if (opt_slotcheck)
            slot_check(fn, "first split");
    }
    opt_promote(f);
    promote_warn = 0;
    if (opt_slotcheck)
        slot_check(fn, "first promote");
    if (inline_calls(f)) {
        f->copies = 1;
        ir_resolve_all(f);
    }
    f = fn;
    if (dev_isdev())
        ir_resolve_all(f);
    if (const_loads())
        ir_resolve_all(f);
    gvn();
    if (opt_cuda || (opt_arch == ARCH_X64 && opt_level >= 1 && !opt_nosplit)) {
        /* arrays handed to functions that are now part of this one (x86-64: a decoder's state record whose
           functions were inlined, its fields then values) */
        ir_resolve_all(f);
        /* ... and again while it brings something: an address read back from a record that was split (what
           a lambda captured by reference) is then seen to be that of a local, which can now be a value too */
        for (round = 0; round < 4 && !opt_nosplit; round++) {
            int split = opt_split(f);
            if (opt_slotcheck)
                slot_check(fn, "second split");
            if (!split && opt_norounds)
                break;
            opt_promote(f);
            if (opt_slotcheck)
                slot_check(fn, "second promote");
            if (!split && !opt_promoted)
                break;
            f->copies = 1;
            ir_resolve_all(f);
            f = fn;
            gvn();
            ir_resolve_all(f);
            if (opt_slotcheck)
                slot_check(fn, "gvn after split");
            if (opt_norounds)
                break;
        }
    }
    if (const_loads()) {
        ir_resolve_all(f);
        gvn();
        ir_resolve_all(f);
    }
    if (opt_dev_fn && ptx_single_trip(f))
        ir_resolve_all(f);
    if (!opt_dev_fn && !opt_cuda && opt_arch == ARCH_X64 && opt_level >= 2)
        sink_calls();
    if (!opt_dev_fn && !opt_cuda && opt_arch == ARCH_X64 && opt_level >= 2 && tail_recursion())
        ir_resolve_all(f);
    if (simplify_cfg()) {
        int rounds = opt_level >= 3 ? 6 : 1;
        do {
            ir_resolve_all(f);
            gvn();
        } while (simplify_cfg() && --rounds);
        ir_resolve_all(f);
    }
    /* (x86-64: what the assumptions and the branches passed say. After the rounds above and with a value numbering
       of its own behind it: measured on ultra, each cheaper place (before the rounds, between them, without the
       numbering) kept the compile time and lost the gain: emul2, refmx 2.5%, targets 3.8% fewer instructions) */
    if (!opt_dev_fn && !opt_cuda && opt_arch == ARCH_X64 && opt_level >= 1 && range_apply()) {
        int rounds = opt_level >= 3 ? 2 : 1;
        ir_resolve_all(f);
        gvn();
        ir_resolve_all(f);
        while (rounds-- > 0 && simplify_cfg()) {
            ir_resolve_all(f);
            gvn();
            ir_resolve_all(f);
        }
    }
    if (!opt_dev_fn && !opt_cuda && opt_arch == ARCH_X64 && opt_level >= 3 && !opt_size) {
        peel_loops(fn);
        f = fn;
    }
    if (!opt_dev_fn && !opt_cuda && opt_arch == ARCH_X64 && opt_level >= 2)
        unselect_calls();
    /* device code: the GPU's assembler moves what it finds worth moving; values moved out of a kernel's loops here
       stay in registers through all of it, and it runs out of them */
    if (opt_dev_fn && opt_dolicm >= 3 && dev_reassoc()) {
        opt_dce(f);
        gvn();
        ir_resolve_all(f);
    }
    if (opt_licm_cost < 0)
        opt_licm_cost = getenv("MCC_LICMCOST") ? atoi(getenv("MCC_LICMCOST")) : 1;
    if (opt_licm_phi < 0)
        opt_licm_phi = getenv("MCC_LICMPHI") ? atoi(getenv("MCC_LICMPHI")) : LICM_PHI_DEFAULT;
    if (!(opt_dev_fn && !opt_dolicm && !opt_licm_phi) && !(opt_cuda && opt_nolicm) && licm())
        ir_resolve_all(f);
    else if (opt_dev_fn && !opt_dolicm && !opt_licm_phi && !getenv("MCC_NODEVLOAD")) {
        int any;
        dl_n = f->nins;
        dl_inv = (u8 *)xmalloc(dl_n + 1);
        memset(dl_inv, 0, dl_n + 1);
        licm_devload = 1;
        any = licm();
        licm_devload = 0;
        free(dl_inv);
        dl_inv = 0;
        if (any) {
            ir_resolve_all(f);
            gvn();
            ir_resolve_all(f);
        }
    }
    /* x86-64: the tests of an || / && chain that the loop does not change, now outside it, grouped, so the group
       leaves the loop too */
    if (!opt_dev_fn && !opt_cuda && opt_arch == ARCH_X64 && opt_level >= 2 && !getenv("MCC_NOREGROUP")) {
        int r;
        for (r = 0; r < 3 && bool_regroup(); r++) /* one loop level per round (licm reports only replacements) */
            if (licm())
                ir_resolve_all(f);
    }
    if (!opt_dev_fn && !opt_cuda && opt_arch == ARCH_X64 && opt_level >= 2 && !opt_size && opt_glibc && opt_obj && !getenv("MCC_NOSINCOS") &&
        fuse_sincos())
        ir_resolve_all(f);
    /* (the host has read its assumptions, range_apply: they go before the loops are copied and made vectors) */
    if (!opt_dev_fn && !opt_cuda && opt_arch == ARCH_X64)
        opt_drop_assumes(f);
    /* (before the vectoriser: the scalar passes that tidy up after it do not know vector code) */
    if (!opt_dev_fn && !opt_cuda && opt_arch == ARCH_X64 && opt_level >= 2 && !opt_size) {
        unswitch(fn);
        f = fn;
    }
    if (opt_level >= 3 && !opt_size && !opt_novec && !opt_no_fp && !(opt_san & SAN_ADDRESS) && (opt_dce(f), opt_vectorise(f))) { /* dead code would only be in the way */
        opt_dce(f);
        inline_note(f->sym, "it holds a vectorised loop, and vector code is not put in line");
        return; /* vector code stays out of the inliner: the scalar passes do not know it */
    }
    opt_dce(f);
    if (opt_slotcheck)
        slot_check(fn, "end");
    inline_save(f);
}

/* x86-64 host: what is computed before a branch and read only on one side of it is computed on that side, where
   a call of a pure function (IF_PURE: atan2, hypot ...) is part of it: `w = f (x); ... a[i] = in ? g (w) : 255`
   called f also where in is 0 (clang sinks the same). The side: a successor of the block with that block as its
   only predecessor, dominating every read. Only pure values with no read left in their block move, the calls and
   what leads to them or from them; loads stay. MCC_NOSINK: off; MCC_SINKLOG: the count per function. */
static int sink_ok(const Ins *i)
{
    if (i->op == OP_CALL)
        return (i->flags & IF_PURE) && !(i->flags & (IF_ASM | IF_ATOMIC | IF_SRET | IF_ALLOCA));
    return (is_pure(i->op) && i->op != OP_ASMOUT && i->op != OP_TLS && i->op != OP_ISCONST) || i->op == OP_SDIV ||
           i->op == OP_UDIV || i->op == OP_SREM || i->op == OP_UREM || i->op == OP_SELECT;
}

static int sink_calls(void)
{
    u32 *total, *out, *lca, *cnt, *tt, *dest, B, v, j, n, *ops, nmoved = 0;
    if (getenv("MCC_NOSINK"))
        return 0;
    for (B = 1, n = 0; B < f->nblk && !n; B++)
        for (v = f->blk[B].first; v && !n; v = f->ins[v].next)
            n = f->ins[v].op == OP_CALL && sink_ok(&f->ins[v]);
    if (!n)
        return 0;
    ir_resolve_all(f);
    compute_dom();
    total = (u32 *)xmalloc(f->nins * 6 * sizeof(u32));
    out = total + f->nins;
    lca = out + f->nins;
    cnt = lca + f->nins;
    tt = cnt + f->nins;
    dest = tt + f->nins;
    memset(total, 0, f->nins * 6 * sizeof(u32));
#define SINK_USE(x, ub) \
    do { \
        u32 x_ = (x), d_ = f->ins[x_].blk, u_ = (ub); \
        if (d_) { \
            total[x_]++; \
            if (u_ != d_) { \
                if (!out[x_]++) { \
                    lca[x_] = u_; \
                } else { \
                    u32 l_ = lca[x_]; \
                    while (!dominates(l_, u_) && l_ != idom[l_]) \
                        l_ = idom[l_]; \
                    lca[x_] = l_; \
                } \
            } \
        } \
    } while (0)
    for (B = 1; B < f->nblk; B++) {
        Block *ub = &f->blk[B];
        if (ub->term == TERM_NONE)
            continue;
        for (v = ub->phis; v; v = f->ins[v].next)
            for (j = 0; j < f->ins[v].b && j < ub->npreds; j++)
                SINK_USE(f->xargs[f->ins[v].a + j], ub->preds[j]);
        for (v = ub->first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            IR_OPS(f, i, ops, n);
            for (j = 0; j < n; j++)
                SINK_USE(ops[j], B);
            if (i->op == OP_CALL)
                SINK_USE(i->c, B);
        }
        if (ub->arg)
            SINK_USE(ub->arg, B);
    }
#undef SINK_USE
    for (B = 1; B < f->nblk; B++) {
        Block *bb = &f->blk[B];
        u32 T[2], ncall[2], q, nx;
        if (bb->term != TERM_BR || bb->succ[0] == bb->succ[1])
            continue;
        for (q = 0; q < 2; q++) {
            u32 t = bb->succ[q];
            T[q] = f->blk[t].npreds == 1 && t != B && f->blk[t].term != TERM_NONE && dominates(B, t) ? t : 0;
            ncall[q] = 0;
        }
        if (!T[0] && !T[1])
            continue;
        for (v = bb->last; v; v = f->ins[v].prev) {
            Ins *i = &f->ins[v];
            u32 t = 0;
            if (!sink_ok(i) || !total[v])
                continue;
            if (out[v]) {
                for (q = 0; q < 2; q++)
                    if (T[q] && dominates(T[q], lca[v]))
                        t = T[q];
                if (!t)
                    continue;
            }
            if (cnt[v]) {
                if (t && tt[v] != t)
                    continue;
                t = tt[v];
            }
            if (!t || t == 0xffffffffU || total[v] != out[v] + cnt[v])
                continue;
            dest[v] = t;
            if (i->op == OP_CALL)
                ncall[t == T[1]]++;
            IR_OPS(f, i, ops, n);
            for (j = 0; j <= n; j++) {
                u32 x;
                if (j == n && i->op != OP_CALL)
                    break;
                x = j < n ? ops[j] : i->c;
                if (f->ins[x].blk != B)
                    continue;
                if (!cnt[x])
                    tt[x] = t;
                else if (tt[x] != t)
                    tt[x] = 0xffffffffU;
                cnt[x]++;
            }
        }
        for (q = 0; q < 2; q++) {
            u32 pos;
            if (!T[q] || !ncall[q] || (q == 1 && T[1] == T[0]))
                continue;
            pos = f->blk[T[q]].first;
            for (v = bb->first; v; v = nx) {
                nx = f->ins[v].next;
                if (dest[v] != T[q])
                    continue;
                ir_remove(f, v);
                if (pos)
                    ir_insert_before(f, pos, v);
                else
                    ir_append(f, T[q], v);
                nmoved++;
            }
        }
    }
    free(total);
    if (nmoved && getenv("MCC_SINKLOG"))
        fprintf(stderr, "sink %s: %lu\n", f->name, (unsigned long)nmoved);
    return nmoved != 0;
}

/* ... and where the choice is a select: `c ? g (f (x)) : k`, f pure and its value read by nothing else, runs f
   whatever c is. The select becomes a branch on c round the side's values (those of its block that only the
   select reads, directly or through each other, a pure call among them), and a phi where the two ways meet; what
   came after the select goes on from there. One select at a time, the uses counted again after each. */
static int unselect_calls(void)
{
    u32 *total = 0, *cnt = 0, *tt, *dest, B, v, j, n, *ops, nuses, nx, nmade = 0;
    int again;
    if (getenv("MCC_NOSINK"))
        return 0;
    do {
        again = 0;
        for (B = 1; B < f->nblk && !again; B++) {
            Block *bb = &f->blk[B];
            u32 s, hascall = 0;
            if (bb->term == TERM_NONE)
                continue;
            for (v = bb->first; v && !hascall; v = f->ins[v].next)
                hascall = f->ins[v].op == OP_CALL && sink_ok(&f->ins[v]);
            if (!hascall)
                continue;
            for (s = bb->last; s && !again; s = f->ins[s].prev) {
                Ins *i = &f->ins[s];
                u32 x[2], ncall[2], q;
                if (i->op != OP_SELECT || i->ty > IT_F64 || i->b == i->c)
                    continue;
                if (!total) {
                    ir_resolve_all(f);
                    i = &f->ins[s];
                    total = count_uses(&nuses);
                    cnt = (u32 *)xmalloc(nuses * 3 * sizeof(u32));
                    tt = cnt + nuses;
                    dest = tt + nuses;
                    memset(cnt, 0, nuses * 3 * sizeof(u32));
                }
                x[0] = i->b;
                x[1] = i->c;
                ncall[0] = ncall[1] = 0;
                for (q = 0; q < 2; q++)
                    if (f->ins[x[q]].blk == B) {
                        cnt[x[q]]++;
                        tt[x[q]] = q + 1;
                    }
                for (v = i->prev; v; v = f->ins[v].prev) {
                    Ins *u = &f->ins[v];
                    u32 t = tt[v];
                    if (!cnt[v] || !sink_ok(u) || t == 0xffffffffU || total[v] != cnt[v])
                        continue;
                    dest[v] = t;
                    if (u->op == OP_CALL)
                        ncall[t - 1]++;
                    IR_OPS(f, u, ops, n);
                    for (j = 0; j <= n; j++) {
                        u32 y;
                        if (j == n && u->op != OP_CALL)
                            break;
                        y = j < n ? ops[j] : u->c;
                        if (f->ins[y].blk != B)
                            continue;
                        if (!cnt[y])
                            tt[y] = t;
                        else if (tt[y] != t)
                            tt[y] = 0xffffffffU;
                        cnt[y]++;
                    }
                }
                if (ncall[0] || ncall[1]) {
                    u32 J = ir_new_block(f), S[2], ph, cond = i->a, ty = i->ty, k;
                    S[0] = ncall[0] ? ir_new_block(f) : 0;
                    S[1] = ncall[1] ? ir_new_block(f) : 0;
                    bb = &f->blk[B];
                    f->blk[J].term = bb->term;
                    f->blk[J].arg = bb->arg;
                    f->blk[J].succ[0] = bb->succ[0];
                    f->blk[J].succ[1] = bb->succ[1];
                    f->blk[J].freq = bb->freq;
                    for (q = 0; q < (bb->term == TERM_BR ? 2u : bb->term == TERM_JMP ? 1u : 0u); q++) {
                        Block *sb = &f->blk[bb->succ[q]];
                        for (k = 0; k < sb->npreds; k++)
                            if (sb->preds[k] == B)
                                sb->preds[k] = J;
                    }
                    for (v = f->ins[s].next; v; v = nx) {
                        nx = f->ins[v].next;
                        ir_remove(f, v);
                        ir_append(f, J, v);
                    }
                    for (v = f->blk[B].first; v; v = nx) {
                        nx = f->ins[v].next;
                        if (v != s && dest[v] && dest[v] != 0xffffffffU && S[dest[v] - 1]) {
                            ir_remove(f, v);
                            ir_append(f, S[dest[v] - 1], v);
                        }
                    }
                    bb = &f->blk[B];
                    bb->term = TERM_BR;
                    bb->arg = cond;
                    for (q = 0; q < 2; q++) {
                        bb->succ[q] = S[q] ? S[q] : J;
                        if (S[q]) {
                            f->blk[S[q]].term = TERM_JMP;
                            f->blk[S[q]].succ[0] = J;
                            f->blk[S[q]].freq = bb->freq;
                            ir_add_pred(f, S[q], B);
                        }
                        ir_add_pred(f, J, S[q] ? S[q] : B);
                    }
                    ph = ir_phi(f, J, (int)ty);
                    f->xargs[f->ins[ph].a] = x[0];
                    f->xargs[f->ins[ph].a + 1] = x[1];
                    f->ins[ph].loc = f->ins[s].loc;
                    ir_replace(f, s, ph);
                    nmade++;
                    again = 1;
                } else {
                    for (v = f->ins[s].prev; v; v = f->ins[v].prev)
                        cnt[v] = tt[v] = dest[v] = 0;
                }
            }
        }
        if (total) {
            free(total);
            free(cnt);
            total = 0;
        }
    } while (again && nmade < 64);
    if (nmade) {
        ir_resolve_all(f);
        compute_dom();
        if (getenv("MCC_SINKLOG"))
            fprintf(stderr, "unselect %s: %lu\n", f->name, (unsigned long)nmade);
    }
    return nmade != 0;
}

/* x86-64 host, the GNU C library: sin (x) and cos (x) of one x are one call of sincos (x, &s, &c), which computes the
   two from one reduction of x (clang does the same). The pair: pure calls (IF_PURE) of the same width on the same value, the
   first dominating the second; the call goes where the first was, the two results through a stack slot (glibc 2.27 or
   newer: the call is by the sincosf64 / sincosf32 alias). ufsm's
   surflabels / patchid / score_par called both side by side (cos 10.9 + sin 7.1 G cycles where clang's sincos took 12.5).
   MCC_NOSINCOS: off. */
int opt_glibc;
#define SINCOS_MAX 64
static int fuse_sincos(void)
{
    u32 b, v, k, j, nc = 0, cv[SINCOS_MAX], ca[SINCOS_MAX], cpos[SINCOS_MAX], pos = 0;
    u8 ck[SINCOS_MAX]; /* bit 0: cos, bit 1: float */
    int any = 0;
    static u32 nm[4];
    static const char *const names[4] = {"sin", "cos", "sinf", "cosf"};
    if (!nm[0])
        for (k = 0; k < 4; k++)
            nm[k] = intern_cstr(names[k]);
    compute_dom();
    for (k = 0; k < nrpo && nc < SINCOS_MAX; k++) {
        b = rpo[k];
        for (v = f->blk[b].first; v && nc < SINCOS_MAX; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            Ins *ce;
            u32 q, name;
            pos++;
            if (i->op != OP_CALL || !(i->flags & IF_PURE) || i->b != 1)
                continue;
            ce = &f->ins[ir_resolve(f, i->c)];
            if (ce->op != OP_ADDR || ce->b || !opt_obj->syms[ce->a].name)
                continue;
            name = opt_obj->syms[ce->a].name;
            for (q = 0; q < 4 && nm[q] != name; q++)
                ;
            if (q == 4 || i->ty != (q >= 2 ? IT_F32 : IT_F64))
                continue;
            cv[nc] = v;
            ca[nc] = ir_resolve(f, f->xargs[i->a]);
            ck[nc] = (u8)q;
            cpos[nc++] = pos; /* (in reverse postorder, so within a block the earlier first) */
        }
    }
    for (k = 0; k < nc; k++) {
        u32 a = cv[k], fb;
        if (!a)
            continue;
        for (j = k + 1; j < nc; j++) {
            u32 bv = cv[j], first, sv, cvv, slot, sz, call, ls, lc, args[3], sym, callee;
            const char *fname;
            int fl = ck[k] >> 1;
            if (!bv || ca[j] != ca[k] || ck[j] != (ck[k] ^ 1))
                continue;
            fb = f->ins[a].blk;
            if (fb == f->ins[bv].blk ? cpos[k] > cpos[j] : !dominates(fb, f->ins[bv].blk))
                continue;
            first = a;
            sv = ck[k] & 1 ? bv : a;
            cvv = ck[k] & 1 ? a : bv;
            sz = fl ? 4 : 8;
            fname = fl ? "sincosf32" : "sincosf64"; /* (glibc 2.27's aliases of sincosf / sincos: a name of the C library's own
                                                     that no program defines, where a static sincos of the unit would be called) */
            sym = obj_named_sym(opt_obj, intern_cstr(fname));
            opt_obj->syms[sym].global = 1;
            callee = ir_addr(f, sym, 0);
            slot = ir_new_slot(f, 2 * sz, sz);
            args[0] = ca[k];
            args[1] = ir_slot_addr(f, slot, 0);
            args[2] = ir_slot_addr(f, slot, sz);
            {
                u32 saved = f->cur;
                f->cur = 0;
                call = ir_call(f, IT_VOID, callee, args, 3, 0xffffffffU, 0);
                f->cur = saved;
            }
            ir_insert_before(f, first, call);
            ls = ir_raw(f, OP_LOAD, fl ? IT_F32 : IT_F64, args[1], 0);
            f->ins[ls].mem = fl ? M_F32 : M_F64;
            ir_insert_before(f, first, ls);
            lc = ir_raw(f, OP_LOAD, fl ? IT_F32 : IT_F64, args[2], 0);
            f->ins[lc].mem = fl ? M_F32 : M_F64;
            ir_insert_before(f, first, lc);
            ir_replace(f, sv, ls);
            ir_replace(f, cvv, lc);
            cv[k] = cv[j] = 0;
            any = 1;
            break;
        }
    }
    return any;
}

static void finish_passes(Func *fn)
{
    /* what is still not known to be constant is taken not to be */
    u32 v, n = 0;
    for (v = 1; v < fn->nins; v++)
        if (fn->ins[v].op == OP_ISCONST && fn->ins[v].blk) {
            ir_replace(fn, v, ir_const(fn, IT_I32, 0));
            n++;
        }
    if (!n)
        return;
    f = fn;
    ir_resolve_all(f);
    gvn();
    if (simplify_cfg()) {
        ir_resolve_all(f);
        gvn();
    }
    ir_resolve_all(f);
    opt_dce(f);
}

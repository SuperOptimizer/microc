/* CFG cleanup, promotion of stack slots to SSA values, dead code removal. */
#include "ir.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

/* Drops unreachable blocks and the edges coming out of them. */
void opt_cfg_clean(Func *f)
{
    u32 *stack = (u32 *)xmalloc(f->nblk * sizeof(u32));
    u32 sp = 0, b, k, n;
    for (b = 1; b < f->nblk; b++)
        f->blk[b].flag = 0;
    stack[sp++] = 1;
    f->blk[1].flag = 1;
    while (sp) {
        Block *bb = &f->blk[stack[--sp]];
        n = bb->term == TERM_BR ? 2 : bb->term == TERM_JMP ? 1 : 0;
        for (k = 0; k < n; k++) {
            if (!f->blk[bb->succ[k]].flag) {
                f->blk[bb->succ[k]].flag = 1;
                stack[sp++] = bb->succ[k];
            }
        }
    }
    for (b = 1; b < f->nblk; b++) {
        Block *bb = &f->blk[b];
        if (!bb->flag) {
            u32 v, nx;
            for (v = bb->first; v; v = nx) {
                nx = f->ins[v].next;
                f->ins[v].blk = 0;
                f->ins[v].prev = f->ins[v].next = 0;
            }
            for (v = bb->phis; v; v = nx) {
                nx = f->ins[v].next;
                f->ins[v].blk = 0;
                f->ins[v].next = 0;
            }
            bb->first = bb->last = bb->phis = 0;
            bb->npreds = 0;
            bb->term = TERM_NONE;
            continue;
        }
        /* The predecessors that cannot be reached go, and with each the argument every phi of the block has for
           it. (The arguments stayed: after the first promotion there are phis, and one of a block that lost a
           predecessor here then had an argument too many, each read for the wrong predecessor from there on -
           csmith seed 1333 at -O2: "inlining met an unmapped value", the argument of the edge that was gone.) */
        n = 0;
        for (k = 0; k < bb->npreds; k++)
            if (f->blk[bb->preds[k]].flag) {
                if (n != k) {
                    u32 v;
                    for (v = bb->phis; v; v = f->ins[v].next)
                        f->xargs[f->ins[v].a + n] = f->xargs[f->ins[v].a + k];
                }
                bb->preds[n++] = bb->preds[k];
            }
        if (n != bb->npreds) {
            u32 v, nx;
            for (v = bb->phis; v; v = nx) {
                Ins *i = &f->ins[v];
                nx = i->next;
                i->b = n;
                if (n == 1) {
                    /* one way in: the phi is that value (a phi that names only itself: of a loop that cannot be
                       entered any more, any value will do) */
                    u32 with = ir_resolve(f, f->xargs[i->a]);
                    if (with == v)
                        with = i->ty == IT_F32 || i->ty == IT_F64 ? ir_fconst_bits(f, i->ty, 0) : ir_const(f, i->ty, 0);
                    i = &f->ins[v];
                    i->op = OP_COPY;
                    i->a = with;
                    i->blk = 0;
                    i->next = 0;
                    f->copies = 1;
                }
            }
            if (n == 1)
                bb->phis = 0;
            bb->npreds = n;
        }
    }
    free(stack);
}

/* ---- slot promotion (after Braun et al., on a complete CFG) ---- */

#define NOVAR 0xffffffffU

static Func *pf;
static u32 *slot_var; /* slot -> variable index or NOVAR */
static u32 *var_slot; /* -g: variable index -> slot */
static u8 *var_mem;
static u32 nvars;
static u32 *defs; /* [block * nvars + var]: value at the end of the block */
static u32 *work; /* phis whose operands are still to be filled */
static u32 nwork, capwork;
static u32 *work_var;
static u8 *dslot; /* -g: by slot, is it a variable's (dwarf_var) */
static u32 *pend, npend, cappend; /* placeholders for values on entry to a block */

static int mem_ty(int mem)
{
    switch (mem) {
    case M_64: return IT_I64;
    case M_F32: return IT_F32;
    case M_F64: return IT_F64;
    case M_V128: return IT_V128;
    case M_V256: return IT_V256;
    case M_V512: return IT_V512;
    }
    return IT_I32;
}

static u32 new_phi(u32 b, u32 var)
{
    u32 v = ir_phi(pf, b, mem_ty(var_mem[var]));
    if (opt_debug && dslot[var_slot[var]])
        ir_dbg_var(pf, v, var_slot[var] + 1); /* the variable's value where paths join */
    if (nwork == capwork) {
        capwork = capwork ? capwork * 2 : 256;
        work = (u32 *)xrealloc(work, capwork * sizeof(u32));
        work_var = (u32 *)xrealloc(work_var, capwork * sizeof(u32));
    }
    work[nwork] = v;
    work_var[nwork++] = var;
    return v;
}

#define READING 0xffffffffU /* in defs: the value is being worked out */

/* The value of var at the end of block b (0: not known yet). A table of blocks x variables while that is small;
   in a large function few of its entries are ever written, and clearing it was the pass (a generated function of
   20000 blocks, promoted again after each loop unswitched: 22 GB of memory cleared, most of the compile), so then
   the entries written are kept in a hash table. */
#define DEF_DENSE 65536 /* entries: a quarter megabyte cleared costs what a few hundred lookups do */
static u64 *dkey; /* b * nvars + var + 1; 0: free */
static u32 *dval, dcap, dn;

static u32 def_slot(u64 key)
{
    u64 h = key * 0x9e3779b97f4a7c15UL;
    u32 k = (u32)(h >> 32) & (dcap - 1);
    while (dkey[k] && dkey[k] != key)
        k = (k + 1) & (dcap - 1);
    return k;
}

static u32 def_get(u32 b, u32 var)
{
    u32 k;
    if (defs)
        return defs[(size_t)b * nvars + var];
    k = def_slot((u64)b * nvars + var + 1);
    return dkey[k] ? dval[k] : 0;
}

static void def_set(u32 b, u32 var, u32 v)
{
    u64 key = (u64)b * nvars + var + 1;
    u32 k;
    if (defs) {
        defs[(size_t)b * nvars + var] = v;
        return;
    }
    k = def_slot(key);
    if (!dkey[k]) {
        if (dn * 2 >= dcap) {
            u64 *ok = dkey;
            u32 *ov = dval, oc = dcap, j;
            dcap *= 2;
            dkey = (u64 *)xmalloc((size_t)dcap * sizeof(u64));
            dval = (u32 *)xmalloc((size_t)dcap * sizeof(u32));
            memset(dkey, 0, (size_t)dcap * sizeof(u64));
            for (j = 0; j < oc; j++)
                if (ok[j]) {
                    k = def_slot(ok[j]);
                    dkey[k] = ok[j];
                    dval[k] = ov[j];
                }
            free(ok);
            free(ov);
            k = def_slot(key);
        }
        dkey[k] = key;
        dn++;
    }
    dval[k] = v;
}

/* A load that comes before any store in its block reads the value on
   entry. That is not known while blocks are still being scanned, so the
   load becomes a copy of a placeholder: an OP_NOP flagged PENDING, with the
   variable in b and the block in c. settle() turns it into a copy of the
   real value the first time someone needs it. */
#define PENDING 0x40
#define SETTLING 0x80

static u32 read_end(u32 b, u32 var);

static u32 settle(u32 v)
{
    for (;;) {
        Ins *i = &pf->ins[v];
        u32 b, var, p, same = 0, a;
        int differ = 0;
        Block *bb;
        if (i->op == OP_COPY) {
            v = i->a;
            continue;
        }
        if (i->op != OP_NOP || !(i->flags & PENDING))
            return v;
        b = i->c;
        var = i->b;
        if (i->flags & SETTLING) {
            /* a loop came back to the block: this is where its phi goes */
            a = new_phi(b, var);
        } else {
            i->flags |= SETTLING;
            bb = &pf->blk[b];
            for (p = 0; p < bb->npreds; p++) {
                a = read_end(bb->preds[p], var);
                if (same && a != same)
                    differ = 1;
                same = a;
            }
            i = &pf->ins[v];
            if (i->op == OP_COPY)
                return settle(v); /* settled meanwhile by the loop case */
            a = differ ? new_phi(b, var) : same;
        }
        i = &pf->ins[v];
        i->op = OP_COPY;
        i->flags = 0;
        i->a = a;
        i->b = i->c = 0;
        pf->copies = 1;
        return a;
    }
}

/* The value of variable var at the end of block b. Where several ways in
   meet, a phi is made only if they bring different values, or if the
   question comes back to the block while it is being answered (a loop). */
static u32 read_end(u32 b, u32 var)
{
    Block *bb = &pf->blk[b];
    u32 d = def_get(b, var);
    u32 v;
    if (d == READING) {
        v = new_phi(b, var);
        def_set(b, var, v);
        return v;
    }
    if (d) {
        v = settle(d);
        def_set(b, var, v);
        return v;
    }
    if (bb->npreds == 0) {
        /* read of an uninitialised variable */
        int ty = mem_ty(var_mem[var]);
        v = ty == IT_F32 || ty == IT_F64 ? ir_fconst(pf, ty, 0.0) : ir_const(pf, ty, 0);
    } else if (bb->npreds == 1) {
        v = read_end(bb->preds[0], var);
    } else {
        u32 p, same = 0;
        int differ = 0;
        def_set(b, var, READING);
        for (p = 0; p < bb->npreds; p++) {
            u32 a = read_end(bb->preds[p], var);
            if (same && a != same)
                differ = 1;
            same = a;
        }
        d = def_get(b, var);
        if (d != READING)
            return d; /* a loop came back here and made the phi */
        v = differ ? new_phi(b, var) : same;
    }
    def_set(b, var, v);
    return v;
}

/* Normalises a value stored to a narrow variable, as a load would. */
static u32 narrow(u32 store, u32 val, int mem)
{
    Ins *i = &pf->ins[val];
    u64 c;
    int op;
    u32 v;
    switch (mem) {
    case M_8S: op = OP_SEXT8; break;
    case M_8U: op = OP_ZEXT8; break;
    case M_16S: op = OP_SEXT16; break;
    case M_16U: op = OP_ZEXT16; break;
    default: return val;
    }
    if (ir_is_const(pf, val, &c)) {
        switch (op) {
        case OP_SEXT8: c = (u64)(i64)(i8)(u8)c; break;
        case OP_ZEXT8: c &= 0xff; break;
        case OP_SEXT16: c = (u64)(i64)(i16)(u16)c; break;
        default: c &= 0xffff; break;
        }
        return ir_const(pf, IT_I32, c);
    }
    if (i->op == op || (i->op == OP_LOAD && i->mem == mem))
        return val;
    if (op == OP_SEXT16 && (i->op == OP_SEXT8 || i->op == OP_ZEXT8))
        return val;
    if (op == OP_ZEXT16 && i->op == OP_ZEXT8)
        return val;
    if ((op == OP_ZEXT8 || op == OP_ZEXT16) && i->op >= OP_EQ && i->op <= OP_UGE)
        return val;
    v = ir_raw(pf, op, IT_I32, val, 0);
    ir_insert_before(pf, store, v);
    return v;
}

u32 opt_promoted; /* how many locals the last opt_promote turned into values */
u32 promote_warn;

/* -Wuninitialized: a load of a local that no path from the entry has stored to (each local is named once). Found
   before the locals become values: a must-analysis of "nothing stored yet" over the blocks come to from the entry. */
/* whether anything uses the value v ("(void)x;" reads x for nothing) */
static int value_used(Func *f, u32 v)
{
    u32 b, x, k, n;
    for (b = 1; b < f->nblk; b++) {
        if (f->blk[b].arg == v)
            return 1;
        for (x = f->blk[b].phis; x; x = f->ins[x].next)
            for (k = 0; k < f->ins[x].b; k++)
                if (f->xargs[f->ins[x].a + k] == v)
                    return 1;
        for (x = f->blk[b].first; x; x = f->ins[x].next) {
            u32 *ops;
            IR_OPS(f, &f->ins[x], ops, n);
            for (k = 0; k < n; k++)
                if (ops[k] == v)
                    return 1;
        }
    }
    return 0;
}

static void uninit_check(Func *f, u32 nvar)
{
    u32 w = (nvar + 63) / 64, b, k, v, changed, *stack, ns = 0;
    u64 *in, *kill, *cur, *warned;
    u8 *reach;
    if (!nvar || (u64)f->nblk * w > (1u << 22))
        return;
    in = (u64 *)xmalloc((size_t)f->nblk * w * 8);
    kill = (u64 *)xmalloc((size_t)f->nblk * w * 8);
    cur = (u64 *)xmalloc(w * 8);
    warned = (u64 *)xmalloc(w * 8);
    reach = (u8 *)xmalloc(f->nblk);
    stack = (u32 *)xmalloc(f->nblk * sizeof(u32));
    memset(in, 0xff, (size_t)f->nblk * w * 8);
    memset(kill, 0, (size_t)f->nblk * w * 8);
    memset(warned, 0, w * 8);
    memset(reach, 0, f->nblk);
    if (f->nblk > 1) {
        reach[1] = 1;
        stack[ns++] = 1;
    }
    while (ns) {
        Block *bb = &f->blk[stack[--ns]];
        for (k = 0; k < 2; k++) {
            u32 s = bb->term == TERM_JMP ? (k ? 0 : bb->succ[0]) : bb->term == TERM_BR ? bb->succ[k] : 0;
            if (s && s < f->nblk && !reach[s]) {
                reach[s] = 1;
                stack[ns++] = s;
            }
        }
    }
    for (b = 1; b < f->nblk; b++)
        for (v = f->blk[b].first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            if (i->op == OP_STORE && f->ins[i->a].op == OP_SLOT && slot_var[f->ins[i->a].a] != NOVAR) {
                u32 x = slot_var[f->ins[i->a].a];
                kill[(size_t)b * w + x / 64] |= (u64)1 << (x % 64);
            }
        }
    do {
        changed = 0;
        for (b = 2; b < f->nblk; b++) {
            Block *bb = &f->blk[b];
            u32 p;
            if (!reach[b])
                continue;
            for (k = 0; k < w; k++)
                cur[k] = ~(u64)0;
            for (p = 0; p < bb->npreds; p++) {
                u32 q = bb->preds[p];
                if (!reach[q])
                    continue;
                for (k = 0; k < w; k++)
                    cur[k] &= in[(size_t)q * w + k] & ~kill[(size_t)q * w + k];
            }
            for (k = 0; k < w; k++)
                if (cur[k] != in[(size_t)b * w + k]) {
                    in[(size_t)b * w + k] = cur[k];
                    changed = 1;
                }
        }
    } while (changed);
    for (b = 1; b < f->nblk; b++) {
        if (!reach[b])
            continue;
        memcpy(cur, in + (size_t)b * w, w * 8);
        for (v = f->blk[b].first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            u32 x, s;
            if ((i->op != OP_STORE && i->op != OP_LOAD) || f->ins[i->a].op != OP_SLOT)
                continue;
            s = f->ins[i->a].a;
            x = slot_var[s];
            if (x == NOVAR)
                continue;
            if (i->op == OP_STORE) {
                cur[x / 64] &= ~((u64)1 << (x % 64));
            } else if (((cur[x / 64] >> (x % 64)) & 1) && s < promote_warn && !((warned[x / 64] >> (x % 64)) & 1) && i->loc && value_used(f, v)) {
                warned[x / 64] |= (u64)1 << (x % 64);
                warnw(W_UNINIT, i->loc, "a local variable is read here before anything is stored in it");
            }
        }
    }
    free(in);
    free(kill);
    free(cur);
    free(warned);
    free(reach);
    free(stack);
}

static int cmp_u32_desc(const void *a, const void *b)
{
    u32 x = *(const u32 *)a, y = *(const u32 *)b;
    return x > y ? -1 : x < y;
}

/* The table of definitions below has an entry for every block and variable. A function of tens of thousands of
   blocks and as many locals (a generated one: a thousand loops in a row, each with its counters, all inlined into
   one) asked for 20 GB and was refused, or was given them. The table is kept to 2^26 entries (256 MB, a tenth of
   what the rest of such a compilation takes): when there are more variables than fit, the ones read and written
   in the most places are promoted and the others stay in memory, which is correct and only slower. */
static void promote_cap(Func *f)
{
    u32 k, b, v, n = 0, cap, *acc, *sorted, least;
    for (k = 0; k < f->nslots; k++)
        n += var_mem[k] < 0xfe;
    /* (device code: 2^28. A kernel is one function that every loop is unrolled into, and a variable left in memory there
       is local memory for every thread the GPU holds: nwc's mega2 wgrad at one tuned schedule, 19270 locals in 7813
       blocks, kept 45544 bytes of them a thread, 2.6 GB on an RTX 5060 Ti, refused. The table is calloc'd and touched
       where it is used: that kernel's compile took 93 MB and 0.47 s with them all, 117 MB and 0.72 s without.
       MCC_PROMOTE_CAP=N: 2^N; MCC_PROMOTE_LOG: say when the cap leaves locals out) */
    cap = (u32)(((size_t)1 << (getenv("MCC_PROMOTE_CAP") ? atoi(getenv("MCC_PROMOTE_CAP")) : opt_dev_fn ? 28 : 26)) / (f->nblk ? f->nblk : 1));
    if (getenv("MCC_PROMOTE_LOG") && n > cap)
        fprintf(stderr, "mcc: promote: %u locals, %u blocks: only %u promoted\n", n, f->nblk, cap);
    if (n <= cap)
        return;
    acc = (u32 *)xmalloc(f->nslots * sizeof(u32));
    sorted = (u32 *)xmalloc(n * sizeof(u32));
    memset(acc, 0, f->nslots * sizeof(u32));
    for (b = 1; b < f->nblk; b++)
        for (v = f->blk[b].first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            if ((i->op == OP_LOAD || i->op == OP_STORE) && f->ins[i->a].op == OP_SLOT)
                acc[f->ins[i->a].a]++;
        }
    n = 0;
    for (k = 0; k < f->nslots; k++)
        if (var_mem[k] < 0xfe)
            sorted[n++] = acc[k];
    qsort(sorted, n, sizeof(u32), cmp_u32_desc);
    least = sorted[cap]; /* (those used as often as the first that does not fit stay out with it) */
    for (k = 0; k < f->nslots; k++)
        if (var_mem[k] < 0xfe && acc[k] <= least)
            var_mem[k] = 0xff;
    free(acc);
    free(sorted);
}

void opt_promote(Func *f)
{
    u32 b, v, k, kk, n, nx, sweep;
    int changed;

    opt_cfg_clean(f);
    if (f->nslots == 0)
        return;
    pf = f;
    slot_var = (u32 *)xmalloc(f->nslots * sizeof(u32));
    var_slot = (u32 *)xmalloc(f->nslots * sizeof(u32));
    var_mem = (u8 *)xmalloc(f->nslots);
    dslot = (u8 *)xmalloc(f->nslots);
    memset(dslot, 0, f->nslots);
    if (opt_debug)
        for (k = dwarf_vars_peek(f->sym); k; k = dwarf_var_next(k))
            if (dwarf_var_slot(k) < f->nslots)
                dslot[dwarf_var_slot(k)] = 1;
    /* 0xfe: not yet seen; 0xff: not promotable */
    memset(var_mem, 0xfe, f->nslots);

    for (b = 1; b < f->nblk; b++) {
        Block *bb = &f->blk[b];
        /* an address that a phi chooses is in use as an address */
        for (v = bb->phis; v; v = f->ins[v].next)
            for (k = 0; k < f->ins[v].b; k++) {
                Ins *o = &f->ins[ir_resolve(f, f->xargs[f->ins[v].a + k])];
                if (o->op == OP_SLOT)
                    var_mem[o->a] = 0xff;
            }
        for (v = bb->first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            u32 *ops;
            IR_OPS(f, i, ops, n);
            if (i->op == OP_CALL && f->ins[i->c].op == OP_SLOT)
                var_mem[f->ins[i->c].a] = 0xff;
            for (k = 0; k < n; k++) {
                Ins *o = &f->ins[ops[k]];
                if (o->op != OP_SLOT)
                    continue;
                if (k == 0 && o->b == 0 && (i->op == OP_LOAD || i->op == OP_STORE)) {
                    u32 size = M_SIZE(i->mem);
                    if (var_mem[o->a] == 0xfe && f->slots[o->a].size == size)
                        var_mem[o->a] = i->mem;
                    else if (var_mem[o->a] != i->mem)
                        var_mem[o->a] = 0xff;
                } else {
                    var_mem[o->a] = 0xff;
                }
            }
        }
        if (bb->arg && f->ins[bb->arg].op == OP_SLOT)
            var_mem[f->ins[bb->arg].a] = 0xff;
    }
    nvars = 0;
    opt_promoted = 0;
    promote_cap(f);
    for (k = 0; k < f->nslots; k++) {
        if (var_mem[k] < 0xfe) {
            var_mem[nvars] = var_mem[k];
            var_slot[nvars] = k;
            slot_var[k] = nvars++;
            f->slots[k].size = 0; /* no longer needs storage */
        } else {
            if (var_mem[k] == 0xfe)
                f->slots[k].size = 0; /* never accessed */
            slot_var[k] = NOVAR;
        }
    }
    opt_promoted = nvars;
    if (promote_warn && warn_on(W_UNINIT))
        uninit_check(f, nvars);
    if (nvars) {
        if ((u64)f->nblk * nvars <= DEF_DENSE) {
            defs = (u32 *)xmalloc((size_t)f->nblk * nvars * sizeof(u32));
            memset(defs, 0, (size_t)f->nblk * nvars * sizeof(u32));
        } else {
            defs = 0;
            dcap = 4096;
            dn = 0;
            dkey = (u64 *)xmalloc((size_t)dcap * sizeof(u64));
            dval = (u32 *)xmalloc((size_t)dcap * sizeof(u32));
            memset(dkey, 0, (size_t)dcap * sizeof(u64));
        }
        nwork = 0;
        npend = 0;

        /* Local pass: thread values through each block. A load before any
           store in its block reads the value at the end of the predecessors. */
        for (b = 1; b < f->nblk; b++) {
            Block *bb = &f->blk[b];
            /* (a block that only reads a variable still ends with the entry value) */
            for (v = bb->first; v; v = nx) {
                Ins *i = &f->ins[v];
                Ins *o;
                u32 var;
                nx = i->next;
                if (i->op != OP_LOAD && i->op != OP_STORE)
                    continue;
                o = &f->ins[i->a];
                if (o->op != OP_SLOT || slot_var[o->a] == NOVAR)
                    continue;
                var = slot_var[o->a];
                if (i->op == OP_STORE) {
                    u32 sl = o->a; /* (narrow may make an instruction, and that may move the table o points into) */
                    u32 nv = narrow(v, ir_resolve(f, i->b), i->mem);
                    def_set(b, var, nv);
                    if (opt_debug && dslot[sl])
                        ir_dbg_var(f, nv, sl + 1); /* -g: the value the variable now has */
                    ir_remove(f, v);
                    f->ins[v].op = OP_NOP;
                } else {
                    u32 cv = def_get(b, var);
                    if (!cv) {
                        /* entry value: a phi placeholder, resolved below */
                        u32 ph;
                        if (bb->npreds == 0) {
                            int ty = mem_ty(var_mem[var]);
                            ph = ty == IT_F32 || ty == IT_F64 ? ir_fconst(f, ty, 0.0) : ir_const(f, ty, 0);
                        } else {
                            ph = ir_raw(f, OP_NOP, mem_ty(var_mem[var]), 0, var);
                            f->ins[ph].c = b;
                            f->ins[ph].flags = PENDING;
                            if (npend == cappend) {
                                cappend = cappend ? cappend * 2 : 256;
                                pend = (u32 *)xrealloc(pend, cappend * sizeof(u32));
                            }
                            pend[npend++] = ph;
                        }
                        def_set(b, var, ph);
                        cv = ph;
                    }
                    ir_replace(f, v, cv);
                }
            }
        }
        for (k = 0; k < npend; k++)
            settle(pend[k]);
        /* Fill phi operands; this may create more phis. */
        for (k = 0; k < nwork; k++) {
            u32 ph = work[k], var = work_var[k], p;
            Block *bb = &f->blk[f->ins[ph].blk];
            for (p = 0; p < bb->npreds; p++) {
                u32 val = read_end(bb->preds[p], var);
                f->xargs[f->ins[ph].a + p] = val;
            }
        }
        /* Remove trivial phis: all operands equal, ignoring self-references. */
        /* removals cascade from operands to users; sweeping the list in
           alternating directions follows the cascade whichever way it runs */
        sweep = 0;
        do {
            changed = 0;
            sweep++;
            for (kk = 0; kk < nwork; kk++) {
                u32 ph = work[(sweep & 1) ? nwork - 1 - kk : kk], same = 0, p;
                Ins *i = &f->ins[ph];
                if (i->op != OP_PHI)
                    continue;
                for (p = 0; p < i->b; p++) {
                    u32 a = ir_resolve(f, f->xargs[i->a + p]);
                    f->xargs[i->a + p] = a;
                    if (a == ph || a == same)
                        continue;
                    if (same) {
                        same = 0xffffffffU;
                        break;
                    }
                    same = a;
                }
                if (same == 0xffffffffU)
                    continue;
                if (same == 0) {
                    int ty = i->ty;
                    same = ty == IT_F32 || ty == IT_F64 ? ir_fconst(f, ty, 0.0) : ir_const(f, ty, 0);
                    i = &f->ins[ph];
                }
                i->op = OP_COPY; /* unlinked from its block below, all at once */
                f->copies = 1;
                i->a = same;
                changed = 1;
            }
        } while (changed);
        if (nwork)
            for (b = 1; b < f->nblk; b++) {
                u32 *link = &f->blk[b].phis;
                while (*link) {
                    Ins *i = &f->ins[*link];
                    if (i->op == OP_PHI) {
                        link = &i->next;
                    } else {
                        *link = i->next;
                        i->blk = 0;
                    }
                }
            }
        free(defs);
        free(dkey);
        free(dval);
        defs = 0;
        dkey = 0;
        dval = 0;
    }
    free(slot_var);
    free(var_slot);
    free(var_mem);
    free(dslot);
    /* copies left behind are resolved by value numbering, which reads
       every operand through them */
}

/* ---- splitting of local arrays and records ---- */

/* A stack slot that is only ever read and written at constant places, each place always as the same kind of
   scalar and no two places overlapping, with its address going nowhere else, is as good as one variable for
   each place: it is replaced by one slot each, which opt_promote then turns into values. Clearing all or
   part of it becomes storing zeros, and a copy of bytes to or from it a load and a store for each place
   (a copy between two such slots gives them the same places; bytes that are only ever copied are places of
   plain words). What unrolled loops leave of the arrays and records of device code. */
typedef struct Place {
    i32 off;
    u32 size;
    u8 mem;
    u32 to;   /* the slot that takes the place over */
    u32 next; /* in the slot's list, by offset */
} Place;

typedef struct SUse {
    u32 v;            /* a load, a store, a clearing, a copy */
    u32 slot[2];      /* 1 + the slot of operand a, of operand b (copy: the source); 0: not a slot */
    i32 off[2];
} SUse;

static Place *places;
static u32 nplaces, capplaces;
static u32 *slot_places; /* by slot: 1 + its first place */
static u8 *slot_bad;
static u8 *slot_mixed;
static int split_changed;

static u32 mem_size(int mem)
{
    return M_SIZE(mem);
}

static void slot_fail(u32 s)
{
    slot_bad[s] = 1;
    split_changed = 1;
}

static int mem_float(int mem)
{
    return mem == M_F32 || mem == M_F64;
}

/* The kind of a place of size bytes that is whole numbers. */
static int mem_int(u32 size)
{
    return size == 8 ? M_64 : size == 4 ? M_32 : size == 2 ? M_16U : M_8U;
}

/* Puts a place into slot s's list unless there is one at off. */
static void place_put(u32 s, i32 off, u32 size, int mem)
{
    u32 *link;
    if (nplaces == capplaces) {
        capplaces = capplaces ? capplaces * 2 : 256;
        places = (Place *)xrealloc(places, capplaces * sizeof(Place));
    }
    for (link = &slot_places[s]; *link && places[*link - 1].off < off; link = &places[*link - 1].next)
        ;
    if (*link && places[*link - 1].off == off)
        return;
    places[nplaces].off = off;
    places[nplaces].size = size;
    places[nplaces].mem = (u8)mem;
    places[nplaces].to = 0;
    places[nplaces].next = *link;
    *link = ++nplaces;
}

/* Slot s is read or written as a mem at off: there is a place for that, or, in device code, the places it
   lies over or in are cut into equal smaller ones of whole numbers that it is made of (the bits of a
   floating value are such a number). If that cannot be, s is not split. */
static void place_add(u32 s, i32 off, int mem)
{
    u32 size = mem_size(mem), p, g = size, lo, hi, *link;
    int n = 0, same = 0;
    if (slot_bad[s])
        return;
    if (off < 0 || (u32)off + size > pf->slots[s].size) {
        slot_fail(s);
        return;
    }
    lo = (u32)off;
    hi = lo + size;
    for (p = slot_places[s]; p; p = places[p - 1].next) {
        Place *q = &places[p - 1];
        if ((u32)q->off >= (u32)off + size || (u32)q->off + q->size <= (u32)off)
            continue;
        if (mem >= M_V128 || q->mem >= M_V128) {
            /* a whole vector (x86-64) is a place of its own, read and written only as that vector */
            if (q->off != off || q->mem != mem)
                slot_fail(s);
            return;
        }
        n++;
        if (q->off == off && q->size == size) {
            same = 1;
            if (q->mem == mem)
                return;
            if (!slot_mixed[s]) {
                slot_mixed[s] = 1; /* read or written as more than one kind: every use is gone over */
                split_changed = 1;
            }
            if (!mem_float(q->mem) && !mem_float(mem))
                return;
            if (!opt_dev_fn && opt_arch != ARCH_X64) {
                slot_fail(s);
                return;
            }
            q->mem = (u8)mem_int(size); /* its bits (x86-64: movd / movq between the register files) */
            split_changed = 1;
            return;
        }
        if (q->size < g)
            g = q->size;
        if ((u32)q->off < lo)
            lo = (u32)q->off;
        if ((u32)q->off + q->size > hi)
            hi = (u32)q->off + q->size;
    }
    (void)same;
    if (!n) {
        place_put(s, off, size, mem_float(mem) || mem >= M_V128 ? mem : mem_int(size));
        split_changed = 1;
        return;
    }
    if (!opt_dev_fn) {
        slot_fail(s);
        return;
    }
    /* every end must be at a multiple of the smallest size */
    if (((u32)off - lo) % g || size % g) {
        slot_fail(s);
        return;
    }
    for (p = slot_places[s]; p; p = places[p - 1].next) {
        Place *q = &places[p - 1];
        if ((u32)q->off >= hi || (u32)q->off + q->size <= lo)
            continue;
        if (((u32)q->off - lo) % g || q->size % g) {
            slot_fail(s);
            return;
        }
    }
    /* out with the places in [lo, hi), in with the small ones */
    for (link = &slot_places[s]; (p = *link) != 0;) {
        Place *q = &places[p - 1];
        if ((u32)q->off >= lo && (u32)q->off < hi) {
            u32 a0 = (u32)q->off, a1 = a0 + q->size;
            *link = q->next;
            q->size = 0;
            /* (remembered below by its range: put back as small ones) */
            q->next = 0;
            q->to = a1; /* scratch */
            q->off = (i32)a0;
            q->mem = 0xff;
        } else {
            link = &q->next;
        }
    }
    {
        u32 k, cnt = nplaces, x;
        for (k = 0; k < cnt; k++)
            if (places[k].mem == 0xff) {
                u32 a0 = (u32)places[k].off, a1 = places[k].to;
                places[k].mem = 0xfe; /* dead */
                places[k].to = 0;
                for (x = a0; x < a1; x += g)
                    place_put(s, (i32)x, g, mem_int(g));
            }
        for (x = (u32)off; x < (u32)off + size; x += g)
            place_put(s, (i32)x, g, mem_int(g));
    }
    split_changed = 1;
}

/* No place of slot s may lie across an end of the range [off, off + n). */
static void place_range(u32 s, i32 off, u32 n)
{
    u32 p;
    if (slot_bad[s])
        return;
    if (off < 0 || (u32)off + n > pf->slots[s].size) {
        slot_bad[s] = 1;
        split_changed = 1;
        return;
    }
    for (p = slot_places[s]; p; p = places[p - 1].next) {
        Place *q = &places[p - 1];
        u32 a0 = (u32)q->off, a1 = a0 + q->size, z0 = (u32)off, z1 = z0 + n;
        if (a0 < z1 && z0 < a1 && !(a0 >= z0 && a1 <= z1)) {
            slot_bad[s] = 1;
            split_changed = 1;
            return;
        }
    }
}

/* The range [off, off + n) of slot s is copied to or from memory that is aligned to al and no more: a place
   in it that is wider, or not at a multiple of its width, cannot be read or written there by itself. */
static void place_align(u32 s, i32 off, u32 n, u32 al)
{
    u32 p;
    if (slot_bad[s])
        return;
    for (p = slot_places[s]; p; p = places[p - 1].next) {
        Place *q = &places[p - 1];
        if (q->off < off || (u32)q->off >= (u32)off + n)
            continue;
        if (q->mem >= M_V128)
            continue; /* (an x86-64 vector is read and written unaligned) */
        if (q->size > al && opt_dev_fn && (al == 1 || al == 2 || al == 4) && (u32)(q->off - off) % al == 0) {
            /* device code: the place is cut into whole numbers that can be */
            place_add(s, q->off, mem_int(al));
            if (slot_bad[s])
                return;
            p = slot_places[s]; /* (the list is another now: from the start) */
            if (!p)
                return;
            q = &places[p - 1];
            if (q->off < off || (u32)q->off >= (u32)off + n)
                continue;
        }
        if (q->size > al || (u32)(q->off - off) % q->size) {
            slot_bad[s] = 1;
            split_changed = 1;
            return;
        }
    }
}

/* The bytes of [off, off + n) of slot s that are in no place become places of words no wider than al. */
static void place_fill(u32 s, i32 off, u32 n, u32 al)
{
    u32 p, pos = (u32)off, end = (u32)off + n;
    if (slot_bad[s])
        return;
    while (pos < end && !slot_bad[s]) {
        u32 lim = end, c;
        for (p = slot_places[s]; p; p = places[p - 1].next) {
            Place *q = &places[p - 1];
            if ((u32)q->off <= pos && pos < (u32)q->off + q->size)
                break;
            if ((u32)q->off > pos) {
                lim = (u32)q->off < end ? (u32)q->off : end;
                p = 0;
                break;
            }
        }
        if (p) {
            pos = (u32)places[p - 1].off + places[p - 1].size;
            continue;
        }
        for (c = 8; c > 1 && (c > al || c > lim - pos || (pos - (u32)off) % c); c >>= 1)
            ;
        place_add(s, (i32)pos, c == 8 ? M_64 : c == 4 ? M_32 : c == 2 ? M_16U : M_8U);
        pos += c;
    }
}

static u32 split_addr(Func *f, u32 at, u32 base, u32 d)
{
    u32 a;
    if (f->ins[base].op == OP_SLOT)
        return ir_slot_addr(f, f->ins[base].a, (i64)(i32)f->ins[base].b + d);
    if (!d)
        return base;
    a = ir_raw(f, OP_ADD, IT_I64, base, ir_const(f, IT_I64, d));
    ir_insert_before(f, at, a);
    return a;
}

static u32 split_ins(Func *f, u32 at, int op, int ty, u32 a, u32 b)
{
    u32 v = ir_raw(f, op, ty, a, b);
    ir_insert_before(f, at, v);
    return v;
}

/* What a load of kind mem at off of the split slot s gives, worked out before the instruction at. */
static u32 split_read(Func *f, u32 at, u32 s, i32 off, int mem)
{
    u32 size = mem_size(mem), p, v, acc = 0;
    int wty = size == 8 ? IT_I64 : IT_I32;
    for (p = slot_places[s]; p && places[p - 1].off < off; p = places[p - 1].next)
        ;
    if (places[p - 1].size == size) {
        int pm = places[p - 1].mem;
        v = split_ins(f, at, OP_LOAD, mem_ty(pm), ir_slot_addr(f, places[p - 1].to, 0), 0);
        f->ins[v].mem = (u8)pm;
        if (pm == mem)
            return v;
    } else {
        for (; p && (u32)places[p - 1].off < (u32)off + size; p = places[p - 1].next) {
            int pm = places[p - 1].mem;
            u32 sh = (u32)(places[p - 1].off - off) * 8;
            v = split_ins(f, at, OP_LOAD, IT_I32, ir_slot_addr(f, places[p - 1].to, 0), 0);
            f->ins[v].mem = (u8)pm;
            if (wty == IT_I64)
                v = split_ins(f, at, OP_ZEXT32, IT_I64, v, 0);
            if (sh)
                v = split_ins(f, at, OP_SHL, wty, v, ir_const(f, wty, sh));
            acc = acc ? split_ins(f, at, OP_OR, wty, acc, v) : v;
        }
        v = acc;
    }
    /* v: the bits, as a whole number */
    if (mem_float(mem))
        return split_ins(f, at, OP_BITCAST, mem_ty(mem), v, 0);
    if (mem == M_8S)
        return split_ins(f, at, OP_SEXT8, IT_I32, v, 0);
    if (mem == M_16S)
        return split_ins(f, at, OP_SEXT16, IT_I32, v, 0);
    return v;
}

/* A store of val as a mem at off of the split slot s, put before the instruction at. */
static void split_write(Func *f, u32 at, u32 s, i32 off, int mem, u32 val)
{
    u32 size = mem_size(mem), p, st;
    int wty = size == 8 ? IT_I64 : IT_I32;
    for (p = slot_places[s]; p && places[p - 1].off < off; p = places[p - 1].next)
        ;
    if (places[p - 1].size == size) {
        int pm = places[p - 1].mem;
        if (mem_float(mem) && !mem_float(pm))
            val = split_ins(f, at, OP_BITCAST, wty, val, 0);
        st = split_ins(f, at, OP_STORE, IT_VOID, ir_slot_addr(f, places[p - 1].to, 0), val);
        f->ins[st].mem = (u8)pm;
        return;
    }
    if (mem_float(mem))
        val = split_ins(f, at, OP_BITCAST, wty, val, 0);
    for (; p && (u32)places[p - 1].off < (u32)off + size; p = places[p - 1].next) {
        int pm = places[p - 1].mem;
        u32 sh = (u32)(places[p - 1].off - off) * 8, x = val, to = places[p - 1].to;
        if (sh)
            x = split_ins(f, at, OP_SHR, wty, x, ir_const(f, wty, sh));
        if (wty == IT_I64)
            x = split_ins(f, at, OP_TRUNC, IT_I32, x, 0);
        st = split_ins(f, at, OP_STORE, IT_VOID, ir_slot_addr(f, to, 0), x);
        f->ins[st].mem = (u8)pm;
    }
}

/* Device code: a load through an address that is one of several locals' (a reference bound to "c ? a : b",
   say) becomes the same choice between what is in each, so that the locals need not stay in memory for
   the address's sake. This is done for locals written only directly and in the entry block, and choices
   that are only read through. Returns whether anything was changed. */
static int select_loads(Func *f)
{
    u32 b, v, k, n, *ops, *dof, nins0 = f->nins;
    u64 cv;
    u8 *drv, *sw;
    int phis, changed = 0;
    drv = (u8 *)xmalloc(f->nins + 1);  /* 1: a choice between addresses of locals; 2: one not to be touched */
    memset(drv, 0, f->nins + 1);
    dof = (u32 *)xmalloc((f->nins + 1) * sizeof(u32)); /* of a choice plus a constant: the choice */
    memset(dof, 0, (f->nins + 1) * sizeof(u32));
    sw = (u8 *)xmalloc(f->nslots + 1); /* the local is written elsewhere, or its address is used otherwise */
    memset(sw, 0, f->nslots + 1);
    for (b = 1; b < f->nblk; b++) {
        for (v = f->blk[b].phis; v; v = f->ins[v].next) {
            IR_OPS(f, &f->ins[v], ops, n);
            for (k = 0; k < n && f->ins[ops[k]].op == OP_SLOT; k++)
                ;
            if (n && k == n && n == f->blk[b].npreds && b != 1)
                drv[v] = 1;
        }
        for (v = f->blk[b].first; v; v = f->ins[v].next)
            if (f->ins[v].op == OP_SELECT && f->ins[f->ins[v].b].op == OP_SLOT && f->ins[f->ins[v].c].op == OP_SLOT)
                drv[v] = 1;
    }
    for (b = 1; b < f->nblk; b++)
        for (v = f->blk[b].first; v; v = f->ins[v].next)
            if (f->ins[v].op == OP_ADD && drv[f->ins[v].a] && ir_is_const(f, f->ins[v].b, &cv))
                dof[v] = f->ins[v].a;
    for (b = 1; b < f->nblk; b++) {
        Block *bb = &f->blk[b];
        for (phis = 1; phis >= 0; phis--)
            for (v = phis ? bb->phis : bb->first; v; v = f->ins[v].next) {
                Ins *i = &f->ins[v];
                int rd = i->op == OP_LOAD && !(i->flags & ~IF_PUN);
                IR_OPS(f, i, ops, n);
                if (i->op == OP_CALL && f->ins[i->c].op == OP_SLOT)
                    sw[f->ins[i->c].a] = 1;
                for (k = 0; k < n; k++) {
                    u32 o = ops[k];
                    if (f->ins[o].op == OP_SLOT) {
                        if (!((rd && k == 0) || (i->op == OP_STORE && k == 0 && b == 1 && !(i->flags & ~IF_PUN)) ||
                              (i->op == OP_MEMCPY && k == 1) || (drv[v] && (phis || k))))
                            sw[f->ins[o].a] = 1;
                    } else if (drv[o]) {
                        if (!((rd && k == 0) || (dof[v] == o && k == 0)))
                            drv[o] = 2;
                    } else if (dof[o]) {
                        if (!(rd && k == 0))
                            drv[dof[o]] = 2;
                    }
                }
            }
        if (bb->arg) {
            if (f->ins[bb->arg].op == OP_SLOT)
                sw[f->ins[bb->arg].a] = 1;
            else if (drv[bb->arg])
                drv[bb->arg] = 2;
            else if (dof[bb->arg])
                drv[dof[bb->arg]] = 2;
        }
    }
    for (b = 1; b < f->nblk; b++) {
        u32 next;
        int clean = 1;
        for (v = f->blk[b].first; v; v = next) {
            u32 a, np, size, db;
            u64 d = 0;
            int mem = f->ins[v].mem, ty = f->ins[v].ty, ok = 1, op = f->ins[v].op, early;
            next = f->ins[v].next;
            if (op == OP_STORE || op == OP_CALL || op == OP_MEMCPY || op == OP_MEMZERO || op == OP_VSTORE || op == OP_BYVAL ||
                op == OP_VASTART)
                clean = 0;
            if (f->ins[v].op != OP_LOAD || (f->ins[v].flags & ~IF_PUN))
                continue;
            a = f->ins[v].a;
            if (v >= nins0 || a >= nins0)
                continue; /* made here */
            if (dof[a]) {
                ir_is_const(f, f->ins[a].b, &d);
                a = dof[a];
            }
            if (!drv[a])
                continue;
            /* (read at the top of the block that chooses, before anything is written there: what each local
               holds at the end of the block it comes from, whatever else is done with it) */
            early = clean && f->ins[a].op == OP_PHI && f->ins[a].blk == b;
            if (drv[a] != 1 && !early)
                continue;
            size = mem_size(mem);
            if (f->ins[a].op == OP_SELECT) {
                ops = &f->ins[a].b;
                n = 2;
            } else {
                IR_OPS(f, &f->ins[a], ops, n);
            }
            for (k = 0; k < n; k++) {
                Ins *o = &f->ins[ops[k]];
                i64 off = (i64)(i32)o->b + (i64)d;
                /* (a choice made by a select is read where the load stood: the same bytes at the same moment,
                   whatever is done with the locals elsewhere) */
                if ((sw[o->a] && !early && f->ins[a].op != OP_SELECT) || off < 0 || (u64)off + size > f->slots[o->a].size)
                    ok = 0;
            }
            if (!ok)
                continue;
            if (f->ins[a].op == OP_SELECT) {
                u32 x = f->ins[a].b, y = f->ins[a].c, lx, ly;
                lx = ir_raw(f, OP_LOAD, ty, ir_slot_addr(f, f->ins[x].a, (i64)(i32)f->ins[x].b + (i64)d), 0);
                f->ins[lx].mem = (u8)mem;
                ir_insert_before(f, v, lx);
                ly = ir_raw(f, OP_LOAD, ty, ir_slot_addr(f, f->ins[y].a, (i64)(i32)f->ins[y].b + (i64)d), 0);
                f->ins[ly].mem = (u8)mem;
                ir_insert_before(f, v, ly);
                f->ins[v].op = OP_SELECT;
                f->ins[v].mem = 0;
                f->ins[v].a = f->ins[a].a;
                f->ins[v].b = lx;
                f->ins[v].c = ly;
                changed = 1;
                continue;
            }
            db = f->ins[a].blk;
            np = ir_phi(f, db, ty);
            for (k = 0; k < n; k++) {
                u32 x = f->xargs[f->ins[a].a + k], l;
                l = ir_raw(f, OP_LOAD, ty, ir_slot_addr(f, f->ins[x].a, (i64)(i32)f->ins[x].b + (i64)d), 0);
                f->ins[l].mem = (u8)mem;
                ir_append(f, f->blk[db].preds[k], l);
                f->xargs[f->ins[np].a + k] = l;
            }
            ir_replace(f, v, np);
            changed = 1;
        }
    }
    free(drv);
    free(dof);
    free(sw);
    return changed;
}

/* Device code: a small local array read or written at an index the program works out, "s[perm[d]] = x" for the
   three axes of a voxel, keeps the array in the thread's local memory: memory a GPU has outside the chip, a store
   and a load there for every element (ufsm's input_rad_k: 23 STL and 19 LDL a thread, 0.85 ms a window where
   nvcc's kernel, whose arrays ptxas could take apart, had no local memory and 0.58). An array of up to IDX_MAX
   elements, all read and written at one width, whose address goes nowhere else: the read is a choice between its
   elements, the write a choice in each element between the value and what was there, and the elements are
   locals that go into registers. An index outside the array chooses nothing (a read: the last element).
   MCC_NOIDXSEL: off. Returns whether anything was changed. */
#define IDX_MAX 4
static int index_slots(Func *f)
{
    u32 b, v, k, n, *ops, *sum, nins0 = f->nins, ns = f->nslots, next;
    u8 *bad, *es, *any;
    int phis, changed = 0;
    if (!ns || getenv("MCC_NOIDXSEL"))
        return 0;
    sum = (u32 *)xmalloc((f->nins + 1) * sizeof(u32)); /* a slot's address plus an index: 1 + the slot's address */
    memset(sum, 0, (f->nins + 1) * sizeof(u32));
    bad = (u8 *)xmalloc(ns * 3 + 3);
    memset(bad, 0, ns * 3 + 3);
    es = bad + ns + 1;  /* the width of its accesses */
    any = es + ns + 1;  /* it has an access at an index */
    for (b = 1; b < f->nblk; b++)
        for (v = f->blk[b].first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            if (i->op == OP_ADD) {
                int sa = f->ins[i->a].op == OP_SLOT, sb = f->ins[i->b].op == OP_SLOT;
                if (sa != sb)
                    sum[v] = 1 + (sa ? i->a : i->b);
            }
        }
    for (b = 1; b < f->nblk; b++) {
        Block *bb = &f->blk[b];
        for (phis = 1; phis >= 0; phis--)
            for (v = phis ? bb->phis : bb->first; v; v = f->ins[v].next) {
                Ins *i = &f->ins[v];
                int acc = !phis && (i->op == OP_LOAD || i->op == OP_STORE) && !(i->flags & ~IF_PUN);
                IR_OPS(f, i, ops, n);
                if (i->op == OP_CALL) {
                    if (f->ins[i->c].op == OP_SLOT)
                        bad[f->ins[i->c].a] = 1;
                    else if (sum[i->c])
                        bad[f->ins[sum[i->c] - 1].a] = 1;
                }
                for (k = 0; k < n; k++) {
                    u32 o = ops[k], sl;
                    int direct = f->ins[o].op == OP_SLOT;
                    if (!direct && !sum[o])
                        continue;
                    sl = direct ? f->ins[o].a : f->ins[sum[o] - 1].a;
                    if (direct && sum[v] == 1 + o)
                        continue; /* (the sum itself) */
                    if (!phis && i->op == OP_MEMZERO && k == 0 && direct && !f->ins[o].b && i->c == f->slots[sl].size)
                        continue; /* (the whole array cleared: a store of 0 to each element, below) */
                    if (!acc || k != 0) {
                        bad[sl] = 1;
                        continue;
                    }
                    {
                        u32 size = mem_size(i->mem), off = direct ? f->ins[o].b : f->ins[sum[o] - 1].b;
                        if (!size || size > 8 || (es[sl] && es[sl] != size) || (i32)off < 0 || off % size)
                            bad[sl] = 1;
                        es[sl] = (u8)size;
                        if (!direct)
                            any[sl] = 1;
                    }
                }
            }
        if (bb->arg) {
            if (f->ins[bb->arg].op == OP_SLOT)
                bad[f->ins[bb->arg].a] = 1;
            else if (sum[bb->arg])
                bad[f->ins[sum[bb->arg] - 1].a] = 1;
        }
    }
    for (k = 0; k < ns; k++)
        if (!any[k] || !es[k] || f->slots[k].size % es[k] || f->slots[k].size / es[k] < 2 || f->slots[k].size / es[k] > IDX_MAX)
            bad[k] = 1;
    for (b = 1; b < f->nblk; b++)
        for (v = f->blk[b].first; v; v = next) {
            Ins *i = &f->ins[v];
            u32 x, sa, sl, idx, cnt, size, r = 0, val;
            int mem, ty, ity;
            next = i->next;
            if (v < nins0 && i->op == OP_MEMZERO && f->ins[i->a].op == OP_SLOT && !bad[f->ins[i->a].a]) {
                sl = f->ins[i->a].a;
                size = es[sl];
                for (k = 0; k < f->slots[sl].size / size; k++) {
                    u32 st = ir_raw(f, OP_STORE, IT_VOID, ir_slot_addr(f, sl, (i64)k * size), ir_const(f, size == 8 ? IT_I64 : IT_I32, 0));
                    f->ins[st].mem = (u8)mem_int(size);
                    ir_insert_before(f, v, st);
                }
                ir_remove(f, v);
                changed = 1;
                continue;
            }
            if (v >= nins0 || (i->op != OP_LOAD && i->op != OP_STORE) || i->a >= nins0 || !sum[i->a])
                continue;
            x = i->a;
            sa = sum[x] - 1;
            sl = f->ins[sa].a;
            if (bad[sl])
                continue;
            idx = f->ins[x].a == sa ? f->ins[x].b : f->ins[x].a;
            ity = f->ins[idx].ty;
            mem = i->mem;
            size = es[sl];
            cnt = f->slots[sl].size / size;
            if (i->op == OP_LOAD) {
                ty = i->ty;
                for (k = cnt; k-- > 0;) {
                    u32 l = ir_raw(f, OP_LOAD, ty, ir_slot_addr(f, sl, (i64)k * size), 0), c, e;
                    f->ins[l].mem = (u8)mem;
                    ir_insert_before(f, v, l);
                    if (k == cnt - 1) {
                        r = l;
                        continue;
                    }
                    c = ir_raw(f, OP_EQ, IT_I32, idx, ir_const(f, ity, (u64)((i64)k * size - (i64)(i32)f->ins[sa].b)));
                    ir_insert_before(f, v, c);
                    if (k == 0) {
                        Ins *iv = &f->ins[v];
                        iv->op = OP_SELECT;
                        iv->mem = 0;
                        iv->a = c;
                        iv->b = l;
                        iv->c = r;
                        break;
                    }
                    e = ir_raw(f, OP_SELECT, ty, c, l);
                    f->ins[e].c = r;
                    ir_insert_before(f, v, e);
                    r = e;
                }
            } else {
                val = i->b;
                ty = f->ins[val].ty;
                for (k = 0; k < cnt; k++) {
                    u32 at = ir_slot_addr(f, sl, (i64)k * size), l, c, e, st;
                    l = ir_raw(f, OP_LOAD, ty, at, 0);
                    f->ins[l].mem = (u8)mem;
                    ir_insert_before(f, v, l);
                    c = ir_raw(f, OP_EQ, IT_I32, idx, ir_const(f, ity, (u64)((i64)k * size - (i64)(i32)f->ins[sa].b)));
                    ir_insert_before(f, v, c);
                    e = ir_raw(f, OP_SELECT, ty, c, val);
                    f->ins[e].c = l;
                    ir_insert_before(f, v, e);
                    st = ir_raw(f, OP_STORE, IT_VOID, at, e);
                    f->ins[st].mem = (u8)mem;
                    ir_insert_before(f, v, st);
                }
                ir_remove(f, v);
            }
            changed = 1;
        }
    free(sum);
    free(bad);
    return changed;
}

/* ---- x86-64: arrays carved out of records and frames ----
   An element of an array at a variable index (the frontend leaves the array's bytes in Ins.c of the sum, see
   parse.c) keeps the whole slot in memory, scalars and all: a decoder's state { bit reader; u32 x[2]; u32 k; }
   read as x[k] was loaded and stored field by field through its whole token loop. A slot whose address goes
   only into loads and stores at constant places and into such sums gets one new slot per array, the sums and
   the loads and stores inside an array moved there; the rest of it can then be split as usual. */
#define CARVE_MAX 8
static int carve_why;
static u8 *carve_bad; /* per value: read by something other than a load or a store as its address */
static u32 carve_nbad;
static int carve_one(Func *f, u32 s)
{
    u32 b, v, k, n, *ops, nreg = 0, ro[CARVE_MAX], re[CARVE_MAX], to[CARVE_MAX], outside = 0;
    int pass;
    /* pass 0 finds the arrays, pass 1 checks every access at a constant place against all of them (one met before
       an array was seen, a copy or clearing of the whole record, may cross it), pass 2 moves them; nothing changes
       before pass 2, so any refusal leaves the function as it was */
    for (pass = 0; pass < 3; pass++) {
        if (pass == 2) {
            if (!nreg || !outside)
                { carve_why = __LINE__; return 0; }
            for (k = 0; k < nreg; k++)
                to[k] = ir_new_slot(f, re[k], f->slots[s].align ? f->slots[s].align : 1);
        }
        for (b = 1; b < f->nblk; b++) {
            Block *bb = &f->blk[b];
            if (bb->term == TERM_NONE)
                continue;
            if (bb->arg && f->ins[bb->arg].op == OP_SLOT && f->ins[bb->arg].a == s)
                { carve_why = __LINE__; return 0; }
            for (v = bb->phis; v; v = f->ins[v].next)
                for (k = 0; k < f->ins[v].b; k++) {
                    u32 x = ir_resolve(f, f->xargs[f->ins[v].a + k]);
                    if (f->ins[x].op == OP_SLOT && f->ins[x].a == s)
                        { carve_why = __LINE__; return 0; }
                }
            for (v = bb->first; v; v = f->ins[v].next) {
                Ins *i = &f->ins[v];
                IR_OPS(f, i, ops, n);
                if (i->op == OP_CALL && f->ins[ir_resolve(f, i->c)].op == OP_SLOT && f->ins[ir_resolve(f, i->c)].a == s)
                    { carve_why = __LINE__; return 0; }
                for (k = 0; k < n; k++) {
                    u32 x = ir_resolve(f, ops[k]), r, sz;
                    i32 off;
                    if (f->ins[x].op != OP_SLOT || f->ins[x].a != s)
                        continue;
                    off = (i32)f->ins[x].b;
                    if (k == 0 && i->op == OP_ADD && i->c && i->ty == IT_I64) {
                        /* an element at a variable index: every use of the sum a load or a store of it */
                        if (off < 0 || (u64)(u32)off + i->c > f->slots[s].size)
                            { carve_why = __LINE__; return 0; }
                        if (pass == 1)
                            continue;
                        if (pass == 0) {
                            if (v < carve_nbad && carve_bad[v]) /* (read by other than a load or store of it: slot_carve) */
                                { carve_why = __LINE__; return 0; }
                            for (r = 0; r < nreg; r++)
                                if (ro[r] == (u32)off && re[r] == i->c)
                                    break;
                            if (r == nreg) {
                                for (r = 0; r < nreg; r++)
                                    if ((u32)off < ro[r] + re[r] && ro[r] < (u32)off + i->c)
                                        { carve_why = __LINE__; return 0; } /* overlapping arrays of different extents */
                                if (nreg == CARVE_MAX)
                                    { carve_why = __LINE__; return 0; }
                                ro[nreg] = (u32)off;
                                re[nreg++] = i->c;
                            }
                        } else {
                            for (r = 0; r < nreg && !(ro[r] == (u32)off && re[r] == i->c); r++)
                                ;
                            {
                                u32 na = ir_slot_addr(f, to[r], 0); /* (first: it may move the table ops points into) */
                                i = &f->ins[v];
                                IR_OPS(f, i, ops, n);
                                ops[k] = na;
                            }
                        }
                        continue;
                    }
                    /* a load / store / clearing / copy at a constant place: inside one array or outside all */
                    if (!((k == 0 && (i->op == OP_LOAD || i->op == OP_STORE || i->op == OP_MEMZERO)) || (k < 2 && i->op == OP_MEMCPY)))
                        { carve_why = 100000 + i->op * 100 + k * 10 + (i->c != 0); return 0; }
                    sz = i->op == OP_MEMZERO || i->op == OP_MEMCPY ? i->c : M_SIZE(i->mem);
                    if (off < 0 || !sz)
                        { carve_why = __LINE__; return 0; }
                    if (pass == 0)
                        continue;
                    if (pass == 1) {
                        int in = 0;
                        for (r = 0; r < nreg; r++)
                            if ((u32)off < ro[r] + re[r] && ro[r] < (u32)off + sz) {
                                if ((u32)off < ro[r] || (u32)off + sz > ro[r] + re[r])
                                    { carve_why = __LINE__; return 0; }
                                in = 1;
                            }
                        if (!in)
                            outside = 1;
                    } else {
                        for (r = 0; r < nreg; r++)
                            if ((u32)off >= ro[r] && (u32)off + sz <= ro[r] + re[r])
                                break;
                        if (r < nreg) {
                            {
                                u32 na = ir_slot_addr(f, to[r], (i64)off - ro[r]);
                                i = &f->ins[v];
                                IR_OPS(f, i, ops, n);
                                ops[k] = na;
                            }
                        } else {
                            u32 q;
                            for (q = 0; q < nreg; q++)
                                if ((u32)off < ro[q] + re[q] && ro[q] < (u32)off + sz)
                                    return -1; /* (cannot be: pass 1 checked every access) */
                        }
                    }
                }
            }
        }
    }
    return 1;
}

static void slot_carve(Func *f)
{
    u32 s, n = f->nslots, b, v;
    int any = 0, log = getenv("MCC_CARVELOG") != 0;
    u8 *cand;
    if (!n)
        return;
    /* carve_one walks the whole function for its slot, and finds nothing to do unless some sum of the slot's
       address has an array's extent: one walk here tells which slots have one (a function of many locals was
       walked once per local, most of mcc's own compile time in its largest functions) */
    cand = (u8 *)xmalloc(n);
    memset(cand, 0, n);
    for (b = 1; b < f->nblk; b++) {
        if (f->blk[b].term == TERM_NONE)
            continue;
        for (v = f->blk[b].first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            if (i->op == OP_ADD && i->c && i->ty == IT_I64) {
                u32 x = ir_resolve(f, i->a);
                if (f->ins[x].op == OP_SLOT && f->ins[x].a < n)
                    cand[f->ins[x].a] = 1;
            }
        }
    }
    /* ... and which values are read by anything but a load or a store as its address (carve_one asked that of every
       sum by a walk of the function each) */
    carve_nbad = f->nins;
    carve_bad = (u8 *)xmalloc(carve_nbad);
    memset(carve_bad, 0, carve_nbad);
    for (b = 1; b < f->nblk; b++) {
        Block *cb = &f->blk[b];
        u32 w, r, n2, *o2;
        if (cb->term == TERM_NONE)
            continue;
        if (cb->arg)
            carve_bad[ir_resolve(f, cb->arg)] = 1;
        for (w = cb->phis; w; w = f->ins[w].next)
            for (r = 0; r < f->ins[w].b; r++)
                carve_bad[ir_resolve(f, f->xargs[f->ins[w].a + r])] = 1;
        for (w = cb->first; w; w = f->ins[w].next) {
            IR_OPS(f, &f->ins[w], o2, n2);
            for (r = 0; r < n2; r++)
                if (!(r == 0 && (f->ins[w].op == OP_LOAD || f->ins[w].op == OP_STORE)))
                    carve_bad[ir_resolve(f, o2[r])] = 1;
            if (f->ins[w].op == OP_CALL)
                carve_bad[ir_resolve(f, f->ins[w].c)] = 1;
        }
    }
    for (s = 0; s < n; s++) {
        int r;
        if (!cand[s] && !log)
            continue;
        r = carve_one(f, s);
        if (log && f->slots[s].size >= 16)
            fprintf(stderr, "carve %s slot %lu size %lu: %d\n", f->name ? f->name : "?", (unsigned long)s, (unsigned long)f->slots[s].size, r * 10000 + (r ? 0 : carve_why));
        if (r < 0)
            die("slot_carve: an access across an array of slot %lu", (unsigned long)s);
        any |= r;
    }
    free(cand);
    free(carve_bad);
    carve_bad = 0;
    carve_nbad = 0;
    if (any)
        ir_resolve_all(f);
}

/* Device code: the alignment (IF_ALIGN, log2) that a part of a copy at byte d has when the copy's address p is that of an object of
   alignment al (the copied type's: a float4 is 16, a __half2 4): the lowest set bit of al and d. Not for an address in the
   function's own frame, whose loads the passes after this one take apart by their flags. */
static u32 split_align(Func *f, u32 p, u32 al, u32 d)
{
    u32 k, a = al ? al : 1;
    u64 c;
    p = ir_resolve(f, p);
    for (k = 0; k < 8 && f->ins[p].op == OP_ADD; k++) {
        if (ir_is_const(f, ir_resolve(f, f->ins[p].b), &c))
            p = ir_resolve(f, f->ins[p].a);
        else if (ir_is_const(f, ir_resolve(f, f->ins[p].a), &c))
            p = ir_resolve(f, f->ins[p].b);
        else
            break;
    }
    if (f->ins[p].op == OP_SLOT)
        return 0;
    if (d)
        while (a > 1 && d % a)
            a >>= 1;
    for (k = 0; a > 1 && k < 7; k++)
        a >>= 1;
    return k;
}

int opt_split(Func *f)
{
    u32 b, v, k, n, nu = 0, capu = 0, nslots = f->nslots, j, p, done = 0;
    SUse *use = 0;
    if (!nslots)
        return 0;
    if (opt_dev_fn && select_loads(f)) {
        ir_resolve_all(f);
        opt_dce(f);
    }
    if (opt_dev_fn && index_slots(f)) {
        ir_resolve_all(f);
        opt_dce(f);
    }
    /* (each round: inlining and the loads above may have left a record parameter read only at known places) */
    if (opt_dev_fn && !opt_noparamfwd && opt_param_fwd(f)) {
        f->copies = 1;
        ir_resolve_all(f);
        opt_dce(f);
    }
    if (!opt_dev_fn && opt_arch == ARCH_X64 && opt_level >= 2 && !getenv("MCC_NOCARVE")) {
        slot_carve(f);
        nslots = f->nslots;
    }
    pf = f;
    slot_bad = (u8 *)xmalloc(nslots);
    memset(slot_bad, 0, nslots);
    slot_mixed = (u8 *)xmalloc(nslots);
    memset(slot_mixed, 0, nslots);
    slot_places = (u32 *)xmalloc(nslots * sizeof(u32));
    memset(slot_places, 0, nslots * sizeof(u32));
    nplaces = 0;
    for (b = 1; b < f->nblk; b++) {
        Block *bb = &f->blk[b];
        int phis;
        for (phis = 1; phis >= 0; phis--) {
            for (v = phis ? bb->phis : bb->first; v; v = f->ins[v].next) {
                Ins *i = &f->ins[v];
                u32 *ops;
                int any = 0;
                SUse u;
                IR_OPS(f, i, ops, n);
                if (i->op == OP_CALL && f->ins[i->c].op == OP_SLOT)
                    slot_bad[f->ins[i->c].a] = 1;
                u.v = v;
                u.slot[0] = u.slot[1] = 0;
                u.off[0] = u.off[1] = 0;
                for (k = 0; k < n; k++) {
                    Ins *o = &f->ins[ops[k]];
                    if (o->op != OP_SLOT)
                        continue;
                    if (phis || (i32)o->b < 0 ||
                        !((k == 0 && (i->op == OP_LOAD || i->op == OP_STORE || i->op == OP_MEMZERO)) || (k < 2 && i->op == OP_MEMCPY))) {
                        slot_bad[o->a] = 1;
                        continue;
                    }
                    u.slot[k] = 1 + o->a;
                    u.off[k] = (i32)o->b;
                    any = 1;
                }
                if (!any)
                    continue;
                if (nu == capu) {
                    capu = capu ? capu * 2 : 256;
                    use = (SUse *)xrealloc(use, capu * sizeof(SUse));
                }
                use[nu++] = u;
            }
        }
        if (bb->arg && f->ins[bb->arg].op == OP_SLOT)
            slot_bad[f->ins[bb->arg].a] = 1;
    }
    /* the places */
    for (j = 0; j < nu; j++) {
        Ins *i = &f->ins[use[j].v];
        if (i->op == OP_LOAD || i->op == OP_STORE)
            place_add(use[j].slot[0] - 1, use[j].off[0], i->mem);
    }
    do {
        split_changed = 0;
        for (j = 0; j < nu; j++) {
            Ins *i = &f->ins[use[j].v];
            u32 s0 = use[j].slot[0], s1 = use[j].slot[1];
            if (i->op == OP_MEMZERO) {
                place_range(s0 - 1, use[j].off[0], i->c);
            } else if (i->op == OP_MEMCPY) {
                int g0 = s0 && !slot_bad[s0 - 1], g1 = s1 && !slot_bad[s1 - 1];
                u32 al = i->mem ? i->mem : 1;
                if (g0 && g1 && s0 == s1) {
                    slot_bad[s0 - 1] = 1;
                    split_changed = 1;
                    continue;
                }
                if (g0)
                    place_range(s0 - 1, use[j].off[0], i->c);
                if (g1)
                    place_range(s1 - 1, use[j].off[1], i->c);
                g0 = s0 && !slot_bad[s0 - 1];
                g1 = s1 && !slot_bad[s1 - 1];
                if (g0 && g1) {
                    int side;
                    for (side = 0; side < 2; side++) {
                        u32 from = (side ? s1 : s0) - 1, to = (side ? s0 : s1) - 1;
                        i32 fo = use[j].off[side], too = use[j].off[!side];
                        for (p = slot_places[from]; p; p = places[p - 1].next) {
                            i32 po = places[p - 1].off;
                            int pm = places[p - 1].mem;
                            if (po < fo || (u32)po >= (u32)fo + i->c)
                                continue;
                            place_add(to, too + (po - fo), pm);
                            if (slot_bad[to] || slot_bad[from])
                                break;
                        }
                    }
                } else if (g0) {
                    place_align(s0 - 1, use[j].off[0], i->c, al);
                    place_fill(s0 - 1, use[j].off[0], i->c, al);
                } else if (g1) {
                    place_align(s1 - 1, use[j].off[1], i->c, al);
                    place_fill(s1 - 1, use[j].off[1], i->c, al);
                }
            }
        }
    } while (split_changed);
    /* a slot that is one scalar already, or is never read or written as scalars, stays as it is */
    for (k = 0; k < nslots; k++) {
        if (slot_bad[k])
            continue;
        p = slot_places[k];
        if (!p || (!slot_mixed[k] && !places[p - 1].next && places[p - 1].off == 0 && places[p - 1].size == f->slots[k].size))
            slot_bad[k] = 2;
    }
    for (j = 0; j < nu; j++) {
        /* (a copy between a slot that is one scalar and one that is split is still taken apart) */
        Ins *i = &f->ins[use[j].v];
        if (i->op == OP_MEMCPY || i->op == OP_MEMZERO)
            for (k = 0; k < 2; k++)
                if (use[j].slot[k] && slot_bad[use[j].slot[k] - 1] == 2 && slot_places[use[j].slot[k] - 1])
                    slot_bad[use[j].slot[k] - 1] = 0;
    }
    for (k = 0; k < nslots; k++)
        if (!slot_bad[k])
            for (p = slot_places[k]; p; p = places[p - 1].next)
                places[p - 1].to = ir_new_slot(f, places[p - 1].size, places[p - 1].size);
    for (j = 0; j < nu; j++) {
        u32 at = use[j].v;
        int op = f->ins[at].op, amem = f->ins[at].mem;
        u32 s0 = use[j].slot[0], s1 = use[j].slot[1];
        int g0 = s0 && !slot_bad[s0 - 1], g1 = s1 && !slot_bad[s1 - 1];
        if (!g0 && !g1)
            continue;
        done = 1;
        if (op == OP_LOAD) {
            u32 val = split_read(f, at, s0 - 1, use[j].off[0], amem);
            ir_replace(f, at, val);
        } else if (op == OP_STORE) {
            u32 val = ir_resolve(f, f->ins[at].b);
            split_write(f, at, s0 - 1, use[j].off[0], amem, val);
            ir_remove(f, at);
            f->ins[at].op = OP_NOP;
        } else if (op == OP_MEMZERO) {
            u32 cnt = f->ins[at].c;
            for (p = slot_places[s0 - 1]; p; p = places[p - 1].next) {
                int pm = places[p - 1].mem;
                u32 st, zv, to = places[p - 1].to;
                if (places[p - 1].off < use[j].off[0] || (u32)places[p - 1].off >= (u32)use[j].off[0] + cnt)
                    continue;
                zv = pm == M_F32 ? ir_fconst(f, IT_F32, 0.0) : pm == M_F64 ? ir_fconst(f, IT_F64, 0.0)
                                                                            : ir_const(f, mem_ty(pm), 0);
                st = ir_raw(f, OP_STORE, IT_VOID, ir_slot_addr(f, to, 0), zv);
                f->ins[st].mem = (u8)pm;
                ir_insert_before(f, at, st);
            }
            ir_remove(f, at);
            f->ins[at].op = OP_NOP;
        } else {
            /* a copy: by the places of a side that is split (both have the same, if both are) */
            int side = g1 ? 1 : 0;
            u32 from = use[j].slot[side] - 1, cnt = f->ins[at].c, dst = f->ins[at].a, src = f->ins[at].b;
            i32 fo = use[j].off[side];
            for (p = slot_places[from]; p; p = places[p - 1].next) {
                u32 d, ld, st, sa, da;
                int pm = places[p - 1].mem;
                i32 po = places[p - 1].off;
                if (po < fo || (u32)po >= (u32)fo + cnt)
                    continue;
                d = (u32)(po - fo);
                if (g1) {
                    sa = ir_slot_addr(f, places[p - 1].to, 0);
                } else {
                    sa = split_addr(f, at, src, d);
                }
                ld = ir_raw(f, OP_LOAD, mem_ty(pm), sa, 0);
                f->ins[ld].mem = (u8)pm;
                if (!g1 && opt_dev_fn)
                    f->ins[ld].flags = (u8)split_align(f, src, f->ins[at].mem, d);
                ir_insert_before(f, at, ld);
                if (g0) {
                    split_write(f, at, s0 - 1, use[j].off[0] + (i32)d, pm, ld);
                } else {
                    da = split_addr(f, at, dst, d);
                    st = ir_raw(f, OP_STORE, IT_VOID, da, ld);
                    f->ins[st].mem = (u8)pm;
                    if (opt_dev_fn)
                        f->ins[st].flags = (u8)split_align(f, dst, f->ins[at].mem, d);
                    ir_insert_before(f, at, st);
                }
            }
            ir_remove(f, at);
            f->ins[at].op = OP_NOP;
        }
    }
    if (done) {
        f->copies = 1;
        ir_resolve_all(f);
    }
    for (k = 0; k < nslots; k++)
        if (!slot_bad[k])
            f->slots[k].size = 0;
    free(use);
    free(slot_bad);
    free(slot_mixed);
    free(slot_places);
    return (int)done;
}

/* ---- dead code elimination ---- */

/* inline assembly whose statement is pure (AsmStmt.pure): alive only through an OP_ASMOUT that is read */
static int dce_pure_asm(Func *f, u32 v)
{
    Ins *i = &f->ins[v];
    u64 idx;
    if (!(i->flags & IF_ASM) || !asm_stmts || !ir_is_const(f, i->c, &idx))
        return 0;
    return asm_stmts[idx].pure;
}

void opt_dce(Func *f)
{
    u8 *live = (u8 *)xmalloc(f->nins);
    u32 *stack = (u32 *)xmalloc(f->nins * sizeof(u32));
    u32 sp = 0, b, v, k, n, nx;
    static int nopuredce = -1;

    if (nopuredce < 0)
        nopuredce = getenv("MCC_NOPUREDCE") != 0;
    memset(live, 0, f->nins);
    for (b = 1; b < f->nblk; b++) {
        Block *bb = &f->blk[b];
        for (v = bb->first; v; v = f->ins[v].next) {
            int op = f->ins[v].op;
            /* (a pure library call, IF_PURE, is only what it returns: unread, it goes. MCC_NOPUREDCE: it stays) */
            if (op == OP_STORE ||
                (op == OP_CALL && !dce_pure_asm(f, v) && (!(f->ins[v].flags & IF_PURE) || (f->ins[v].flags & (IF_SRET | IF_ASM | IF_ATOMIC | IF_ALLOCA)) ||
                                   nopuredce)) ||
                op == OP_MEMCPY || op == OP_MEMZERO || op == OP_PARAM || op == OP_VSTORE || op == OP_ASSUME ||
                (op == OP_XI && (f->ins[v].flags & XI_EFFECT))) {
                live[v] = 1;
                stack[sp++] = v;
            }
        }
        if (bb->arg && !live[bb->arg]) {
            live[bb->arg] = 1;
            stack[sp++] = bb->arg;
        }
    }
    while (sp) {
        Ins *i = &f->ins[stack[--sp]];
        u32 *ops;
        IR_OPS(f, i, ops, n);
        if (i->op == OP_CALL && i->c && !live[i->c]) {
            live[i->c] = 1;
            stack[sp++] = i->c;
        }
        for (k = 0; k < n; k++) {
            u32 a = ops[k];
            if (a && !live[a]) {
                live[a] = 1;
                stack[sp++] = a;
            }
        }
    }
    for (b = 1; b < f->nblk; b++) {
        Block *bb = &f->blk[b];
        u32 *link = &bb->phis;
        while (*link) {
            if (live[*link])
                link = &f->ins[*link].next;
            else
                *link = f->ins[*link].next;
        }
        for (v = bb->first; v; v = nx) {
            nx = f->ins[v].next;
            if (!live[v])
                ir_remove(f, v);
        }
    }
    free(live);
    free(stack);
}

/* Device code: a record passed by value arrives as doublewords (OP_PARAM), stored to a slot at the start; its
   fields are then read from there, in widths of their own, which keeps the slot from becoming values (and
   leaves its pointers as ones of unknown memory to the PTX writer). When a slot is written only in the entry
   block, by such doublewords or by zeroing, before any read, and its address goes nowhere but to loads (at
   known places, or through a choice between two such slots), each load from it is the bits of the doubleword
   it falls in. Returns how many loads were replaced. */
#define PF_ZERO 0xffffffffU /* in word: the doubleword is zero */

static u32 *pf_word, *pf_base;
static u8 *pf_bad;

/* the slot and offset of address a when it is a place in a slot that can be read so; else 0 */
static int pf_place(Func *f, u32 a, u32 *s, u32 *off)
{
    Ins *o = &f->ins[ir_resolve(f, a)];
    if (o->op != OP_SLOT || pf_bad[o->a] || (i32)o->b < 0)
        return 0;
    *s = o->a;
    *off = o->b;
    return 1;
}

/* the value a load of kind mem, type ty, at offset off of slot s reads, made before instruction at; 0 if
   it falls across doublewords or in one not written */
static u32 pf_extract(Func *f, u32 at, u32 s, u32 off, int mem, int ty)
{
    u32 size = mem <= M_8U ? 1 : mem <= M_16U ? 2 : mem == M_32 || mem == M_F32 ? 4 : 8, w = off / 8, sh = off % 8, x, wv;
    if (sh + size > 8 || off + size > f->slots[s].size || !(wv = pf_word[pf_base[s] + w]))
        return 0;
    if ((ty != IT_I32 && ty != IT_I64 && ty != IT_F32 && ty != IT_F64) || (ty == IT_I64 && size < 8 && mem != M_8U && mem != M_16U))
        return 0; /* (a widening that would want the sign: left to the load) */
    if (wv == PF_ZERO)
        return ty == IT_F32 || ty == IT_F64 ? ir_fconst(f, ty, 0.0) : ir_const(f, ty, 0);
    x = wv - 1;
    if (sh) {
        x = ir_raw(f, OP_SHR, IT_I64, x, ir_const(f, IT_I64, 8 * sh));
        ir_insert_before(f, at, x);
    }
    if (size < 8) {
        u32 t = ir_raw(f, OP_TRUNC, IT_I32, x, 0);
        int ext = mem == M_8S ? OP_SEXT8 : mem == M_8U ? OP_ZEXT8 : mem == M_16S ? OP_SEXT16 : mem == M_16U ? OP_ZEXT16 : 0;
        ir_insert_before(f, at, t);
        x = t;
        if (ext) {
            x = ir_raw(f, ext, IT_I32, t, 0);
            ir_insert_before(f, at, x);
        }
    }
    if (ty == IT_F32 || ty == IT_F64) {
        u32 c = ir_raw(f, OP_BITCAST, ty, x, 0);
        ir_insert_before(f, at, c);
        x = c;
    } else if (ty == IT_I64 && size < 8) {
        u32 c = ir_raw(f, OP_ZEXT32, IT_I64, x, 0);
        ir_insert_before(f, at, c);
        x = c;
    }
    return x;
}

int opt_param_fwd(Func *f)
{
    u32 b, v, k, n, s, nslots = f->nslots, done = 0, nw = 0, *ops, nsel;
    u32 *wblk, *wpos, ord = 0; /* the block that writes the slot, and the place of its last write there */
    u8 *sel; /* by value: a choice between two slot places, used only as the address of loads (2), or not (1) */
    int changed;
    if (!nslots || f->nblk < 2)
        return 0;
    pf_bad = (u8 *)xmalloc(nslots);
    memset(pf_bad, 0, nslots);
    wblk = (u32 *)xmalloc(2 * (size_t)nslots * sizeof(u32));
    wpos = wblk + nslots;
    memset(wblk, 0, 2 * (size_t)nslots * sizeof(u32));
    pf_base = (u32 *)xmalloc((nslots + 1) * sizeof(u32));
    for (s = 0; s < nslots; s++) {
        pf_base[s] = nw;
        nw += (f->slots[s].size + 7) / 8;
    }
    pf_word = (u32 *)xmalloc((nw + 1) * sizeof(u32));
    memset(pf_word, 0, (nw + 1) * sizeof(u32));
    /* a field of a choice between two slot places is the choice between the two fields (until nothing changes:
       blocks are not in dominance order) */
    do {
        changed = 0;
        for (b = 1; b < f->nblk; b++)
            for (v = f->blk[b].first; v; v = f->ins[v].next) {
                Ins *i = &f->ins[v];
                u32 sv, cv, x, y, c2;
                u64 c;
                Ins *si;
                if (i->op != OP_ADD || i->ty != IT_I64)
                    continue;
                sv = ir_resolve(f, i->a);
                cv = ir_resolve(f, i->b);
                if (f->ins[sv].op != OP_SELECT) {
                    u32 t = sv;
                    sv = cv;
                    cv = t;
                }
                si = &f->ins[sv];
                if (si->op != OP_SELECT || !ir_is_const(f, cv, &c) || (i64)c != (i32)c)
                    continue;
                x = ir_resolve(f, si->b);
                y = ir_resolve(f, si->c);
                if (f->ins[x].op != OP_SLOT || f->ins[y].op != OP_SLOT)
                    continue;
                x = ir_slot_addr(f, f->ins[x].a, (i64)(i32)f->ins[x].b + (i64)c);
                y = ir_slot_addr(f, f->ins[y].a, (i64)(i32)f->ins[y].b + (i64)c);
                c2 = ir_raw(f, OP_SELECT, IT_I64, f->ins[sv].a, x);
                f->ins[c2].c = y;
                ir_insert_before(f, v, c2);
                ir_replace(f, v, c2);
                done++; /* (the copies left are resolved by the caller) */
                changed = 1;
            }
    } while (changed);
    nsel = f->nins;
    sel = (u8 *)xmalloc(nsel + 1);
    memset(sel, 0, nsel + 1);
    /* choices between two slot places */
    for (v = 1; v < f->nins; v++) {
        Ins *i = &f->ins[v];
        if (i->op == OP_SELECT && i->blk && f->ins[ir_resolve(f, i->b)].op == OP_SLOT && f->ins[ir_resolve(f, i->c)].op == OP_SLOT)
            sel[v] = 2;
    }
    for (b = 1; b < f->nblk; b++) {
        Block *bb = &f->blk[b];
        int phis;
        for (phis = 1; phis >= 0; phis--)
            for (v = phis ? bb->phis : bb->first; v; v = f->ins[v].next) {
                Ins *i = &f->ins[v];
                ord++;
                if (i->op == OP_COPY)
                    continue; /* seen through where it is read */
                IR_OPS(f, i, ops, n);
                if (i->op == OP_CALL && f->ins[i->c].op == OP_SLOT)
                    pf_bad[f->ins[i->c].a] = 1;
                for (k = 0; k < n; k++) {
                    u32 ov = ir_resolve(f, ops[k]);
                    Ins *o = &f->ins[ov];
                    i32 off;
                    if (ov < nsel && sel[ov] && (phis || k != 0 || i->op != OP_LOAD))
                        sel[ov] = 1; /* the choice is used otherwise */
                    if (o->op != OP_SLOT)
                        continue;
                    s = o->a;
                    off = (i32)o->b;
                    if (i->op == OP_SELECT && v < nsel && sel[v] && k > 0)
                        continue; /* decided below */
                    if (phis || off < 0 || !((k == 0 && (i->op == OP_LOAD || i->op == OP_STORE || i->op == OP_MEMZERO)))) {
                        pf_bad[s] = 1;
                        continue;
                    }
                    if (i->op == OP_LOAD)
                        continue; /* (checked below, when the writes are known) */
                    if (wblk[s] && wblk[s] != b) {
                        pf_bad[s] = 1; /* written in two blocks */
                        continue;
                    }
                    wblk[s] = b;
                    wpos[s] = ord;
                    if (i->op == OP_MEMZERO) {
                        /* (the doublewords it covers whole are zero; one it covers in part is no longer known) */
                        u32 w, end = (u32)off + i->c;
                        if (end > f->slots[s].size) {
                            pf_bad[s] = 1;
                            continue;
                        }
                        for (w = (u32)off / 8; w * 8 < end; w++)
                            pf_word[pf_base[s] + w] = w * 8 >= (u32)off && (w * 8 + 8 <= end || w * 8 + 8 >= f->slots[s].size) ? PF_ZERO : 0;
                    } else {
                        u32 pv = ir_resolve(f, i->b);
                        u64 c;
                        if (i->mem != M_64 || (off & 7) || (u32)off + 8 > f->slots[s].size ||
                            !((f->ins[pv].op == OP_PARAM && f->ins[pv].ty == IT_I64) || (ir_is_const(f, pv, &c) && c == 0))) {
                            pf_bad[s] = 1;
                            continue;
                        }
                        pf_word[pf_base[s] + (u32)off / 8] = f->ins[pv].op == OP_PARAM ? pv + 1 : PF_ZERO;
                    }
                }
            }
        if (bb->arg && f->ins[bb->arg].op == OP_SLOT)
            pf_bad[f->ins[bb->arg].a] = 1;
    }
    /* every read comes after the writes: in their block after the last, or in a block that it dominates (the
       values written are the same each time the block runs) */
    opt_dom(f);
    ord = 0;
    for (b = 1; b < f->nblk; b++) {
        Block *bb = &f->blk[b];
        for (v = bb->phis; v; v = f->ins[v].next)
            ord++;
        for (v = bb->first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            u32 a, two[2], nt = 0, j;
            ord++;
            if (i->op != OP_LOAD)
                continue;
            a = ir_resolve(f, i->a);
            if (f->ins[a].op == OP_SLOT)
                two[nt++] = f->ins[a].a;
            else if (a < nsel && sel[a] == 2) {
                two[nt++] = f->ins[ir_resolve(f, f->ins[a].b)].a;
                two[nt++] = f->ins[ir_resolve(f, f->ins[a].c)].a;
            }
            for (j = 0; j < nt; j++) {
                s = two[j];
                if (wblk[s] && !(b == wblk[s] ? ord > wpos[s] : opt_dominates(wblk[s], b)))
                    pf_bad[s] = 1;
            }
        }
    }
    /* a choice used otherwise lets both slots out */
    for (v = 1; v < nsel; v++)
        if (sel[v] == 1) {
            pf_bad[f->ins[ir_resolve(f, f->ins[v].b)].a] = 1;
            pf_bad[f->ins[ir_resolve(f, f->ins[v].c)].a] = 1;
        }
    {
        for (b = 1; b < f->nblk; b++) {
            u32 nx;
            for (v = f->blk[b].first; v; v = nx) {
                Ins *i = &f->ins[v];
                u32 a, sa, oa, sb2, ob, x, y;
                nx = i->next;
                if (i->op != OP_LOAD)
                    continue;
                a = ir_resolve(f, i->a);
                if (pf_place(f, a, &sa, &oa)) {
                    x = pf_extract(f, v, sa, oa, i->mem, i->ty);
                } else if (a < nsel && f->ins[a].op == OP_SELECT && sel[a] == 2 &&
                           pf_place(f, f->ins[a].b, &sa, &oa) && pf_place(f, f->ins[a].c, &sb2, &ob)) {
                    int mem = i->mem, ty = i->ty; /* (read first: the first extraction may move the table) */
                    x = pf_extract(f, v, sa, oa, mem, ty);
                    y = x ? pf_extract(f, v, sb2, ob, mem, ty) : 0;
                    if (x && y) {
                        u32 c = ir_raw(f, OP_SELECT, f->ins[v].ty, f->ins[a].a, x);
                        f->ins[c].c = y;
                        ir_insert_before(f, v, c);
                        x = c;
                    } else {
                        x = 0;
                    }
                } else {
                    continue;
                }
                if (!x)
                    continue;
                ir_replace(f, v, x);
                done++;
            }
        }
    }
    {
        /* a slot no longer read (now, or after an earlier round): its writes go too (else they stay, as stores to
           local memory) */
        u8 *rdl = (u8 *)xmalloc(nslots);
        memset(rdl, 0, nslots);
        for (v = 1; v < f->nins; v++) {
            Ins *i = &f->ins[v];
            if (!i->blk || i->op == OP_COPY || i->op == OP_STORE || i->op == OP_MEMZERO)
                continue; /* (a slot written as a value, or by a copy, is not one of these) */
            IR_OPS(f, i, ops, n);
            for (k = 0; k < n; k++) {
                u32 o = ir_resolve(f, ops[k]);
                if (f->ins[o].op == OP_SLOT)
                    rdl[f->ins[o].a] = 1;
            }
        }
        for (v = 1; v < f->nins; v++) {
            Ins *i = &f->ins[v];
            u32 o;
            if (!i->blk || (i->op != OP_STORE && i->op != OP_MEMZERO))
                continue;
            o = ir_resolve(f, i->a);
            if (f->ins[o].op == OP_SLOT && !pf_bad[f->ins[o].a] && !rdl[f->ins[o].a]) {
                ir_remove(f, v);
                f->ins[v].op = OP_NOP;
                done++;
            }
        }
        free(rdl);
    }
    free(pf_bad);
    free(pf_base);
    free(pf_word);
    free(wblk);
    free(sel);
    return (int)done;
}

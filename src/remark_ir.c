/* remark_ir.c: the performance remarks of host code (-Rperf, MCC_PERF_REMARKS; sass/remark.h), made from a function's
   IR as it goes to instruction selection: what in a loop costs more than the source needs it to, and what to change
   in the source. The vectoriser says why a loop was not vectorised itself (opt_vec.c MISS), x64.c what was spilled. */
#include "cc.h"
#include "../sass/remark.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* in_cycle[b] = 1 for the blocks on a cycle of the graph (succ(b, k, ctx): the k-th successor of b, 0 for none;
   blocks 1 .. n-1): an iterative Tarjan */
void perf_cycles(u32 n, u32 (*succ)(u32, u32, void *), void *ctx, u8 *in_cycle)
{
    u32 *idx = (u32 *)xmalloc(n * sizeof(u32)), *low = (u32 *)xmalloc(n * sizeof(u32)), *stk = (u32 *)xmalloc(n * sizeof(u32));
    u32 *cs = (u32 *)xmalloc(n * sizeof(u32)), *ck = (u32 *)xmalloc(n * sizeof(u32)), *ons = (u32 *)xmalloc(n * sizeof(u32));
    u32 next = 1, sp = 0, csp = 0, r, b, s;
    memset(idx, 0, n * sizeof(u32));
    memset(ons, 0, n * sizeof(u32));
    memset(in_cycle, 0, n);
    for (r = 1; r < n; r++) {
        if (idx[r])
            continue;
        idx[r] = low[r] = next++;
        stk[sp++] = r;
        ons[r] = 1;
        cs[csp] = r;
        ck[csp++] = 0;
        while (csp) {
            b = cs[csp - 1];
            s = succ(b, ck[csp - 1]++, ctx);
            if (s == (u32)-1) {
                /* b is done */
                csp--;
                if (low[b] == idx[b]) {
                    u32 w, cnt = 0, first = sp;
                    do {
                        w = stk[--first];
                        cnt++;
                    } while (w != b);
                    for (; sp > first;) {
                        w = stk[--sp];
                        ons[w] = 0;
                        if (cnt > 1)
                            in_cycle[w] = 1;
                    }
                }
                if (csp) {
                    u32 p = cs[csp - 1];
                    if (low[b] < low[p])
                        low[p] = low[b];
                }
                continue;
            }
            if (!s || s >= n)
                continue;
            if (s == b)
                in_cycle[b] = 1;
            if (!idx[s]) {
                idx[s] = low[s] = next++;
                stk[sp++] = s;
                ons[s] = 1;
                cs[csp] = s;
                ck[csp++] = 0;
            } else if (ons[s] && idx[s] < low[b]) {
                low[b] = idx[s];
            }
        }
    }
    free(idx);
    free(low);
    free(stk);
    free(cs);
    free(ck);
    free(ons);
}

static u32 ir_succ(u32 b, u32 k, void *ctx)
{
    Func *f = (Func *)ctx;
    Block *bb = &f->blk[b];
    u32 ns = bb->term == TERM_BR ? 2 : bb->term == TERM_JMP ? 1 : 0;
    if (bb->term == TERM_NONE)
        ns = 0;
    return k < ns ? bb->succ[k] : (u32)-1;
}

/* "file:line:col" of v, or of what comes before it in its block */
void perf_loc(Func *f, u32 v, char *out)
{
    const char *file;
    u32 line, col, loc = 0, w;
    for (w = v; w && !loc; w = f->ins[w].prev)
        loc = f->ins[w].loc;
    if (!loc && v && f->ins[v].blk)
        for (w = f->blk[f->ins[v].blk].first; w && !loc; w = f->ins[w].next)
            loc = f->ins[w].loc;
    if (!loc) {
        strcpy(out, "-");
        return;
    }
    loc_line(loc, &file, &line, &col);
    sprintf(out, "%.200s:%lu:%lu", file, (unsigned long)line, (unsigned long)col);
}

const char *inline_why_not(u32 sym); /* opt_inline.c */

static int defined_outside(Func *f, u32 v, const u8 *in_loop)
{
    u64 c;
    v = ir_resolve(f, v);
    return ir_is_const(f, v, &c) || !f->ins[v].blk || !in_loop[f->ins[v].blk];
}

void perf_ir_remarks(Func *f, Obj *o)
{
    u8 *in_loop, *slot_said;
    u32 b, v;
    char where[256];
    const char *fn = intern_str(o->syms[f->sym].name);
    if (!perf_remark_all() || f->nblk < 2)
        return;
    in_loop = (u8 *)xmalloc(f->nblk);
    perf_cycles(f->nblk, ir_succ, f, in_loop);
    slot_said = (u8 *)xmalloc(f->nslots + 1);
    memset(slot_said, 0, f->nslots + 1);
    for (b = 1; b < f->nblk; b++) {
        if (!in_loop[b] || f->blk[b].term == TERM_NONE)
            continue;
        for (v = f->blk[b].first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            if ((i->op == OP_SDIV || i->op == OP_UDIV || i->op == OP_SREM || i->op == OP_UREM) && !IT_ISVEC(i->ty)) {
                u64 c;
                if (ir_is_const(f, ir_resolve(f, i->b), &c))
                    continue;
                perf_loc(f, v, where);
                if (defined_outside(f, i->b, in_loop))
                    perf_remark(fn, "div-in-loop", -1, where,
                                "%s by a value that is the same every time round the loop: a %d-bit division each time "
                                "(some 20 to 40 cycles); fix: if it is a power of two, keep its log2 and shift (and mask "
                                "for %%); else work out a multiply-and-shift reciprocal once before the loop, or make the "
                                "divisor a constant the compiler can see",
                                i->op == OP_SREM || i->op == OP_UREM ? "a remainder" : "a division", i->ty == IT_I64 ? 64 : 32);
                else
                    perf_remark(fn, "div-in-loop", -1, where,
                                "%s by a value known only at run time, in a loop: a %d-bit division each time round "
                                "(some 20 to 40 cycles); fix: a power of two as a shift, a constant divisor, or 32-bit "
                                "operands where 64 are not needed",
                                i->op == OP_SREM || i->op == OP_UREM ? "a remainder" : "a division", i->ty == IT_I64 ? 64 : 32);
            } else if (i->op == OP_FDIV && !IT_ISVEC(i->ty) && !(f->fp & 4) && defined_outside(f, i->b, in_loop)) {
                double d;
                if (ir_is_fconst(f, ir_resolve(f, i->b), &d))
                    continue; /* (by a constant: the optimiser does what it may) */
                perf_loc(f, v, where);
                perf_remark(fn, "fdiv-in-loop", -1, where,
                            "a floating division by a value that is the same every time round the loop (some 10 to 20 "
                            "cycles, where a product is 4); fix: multiply by its reciprocal, worked out before the loop, "
                            "or -freciprocal-math (in -ffast-math) to let the compiler do it");
            } else if ((i->op == OP_LOAD || i->op == OP_STORE) && f->ins[ir_resolve(f, i->a)].op == OP_SLOT) {
                Ins *a = &f->ins[ir_resolve(f, i->a)];
                if (a->a >= f->nslots || slot_said[a->a] || f->slots[a->a].size != M_SIZE(i->mem))
                    continue; /* (once a variable; an array or a record is memory anyway) */
                slot_said[a->a] = 1;
                perf_loc(f, v, where);
                perf_remark(fn, "local-in-memory", -1, where,
                            "a local variable of %lu bytes is %s memory in a loop, not kept in a register: its address "
                            "is taken (passed to a function, kept in a pointer) or it is volatile; fix: work on a copy in "
                            "a local whose address is not taken, and store it back after the loop",
                            (unsigned long)f->slots[a->a].size, i->op == OP_LOAD ? "read from" : "written to");
            } else if (i->op == OP_CALL && !(i->flags & (IF_ASM | IF_ATOMIC | IF_ALLOCA)) &&
                       f->ins[ir_resolve(f, i->c)].op == OP_ADDR) {
                u32 cs = f->ins[ir_resolve(f, i->c)].a;
                const char *why = inline_why_not(cs);
                if (!why)
                    continue;
                perf_loc(f, v, where);
                perf_remark(fn, "not-inlined", -1, where,
                            "the call of %.100s in a loop is not inlined: %.150s; fix: %s", intern_str(o->syms[cs].name),
                            why,
                            strstr(why, "limit") ? "declare it static inline (a higher limit) or "
                                                   "__attribute__((always_inline)), or -finline-limit=N, or take the "
                                                   "rarely run part of it out into a function of its own"
                                                 : "move the loop into the function, or the part of it the loop needs "
                                                   "into a small function of its own");
            }
        }
    }
    free(slot_said);
    free(in_loop);
}

/* asan.c: -fsanitize=address on x86-64 Linux host code - the checks put into a function's IR before its code is made
   (x64_gen). The run time is libc/src/asan.c: a shadow byte for each 8 bytes of memory at (addr >> 3) + 0x7fff8000
   (0: all 8 can be used, 1-7: the first k, negative: none - a redzone or freed memory).

   - Each load and store whose address is not a frame slot or an object's at a fixed offset (those are known to be
     inside it) is preceded by a call of __asan_loadN / __asan_storeN (N 1 2 4 8 16) with its address, or of
     __asan_loadn / __asan_storen with the address and the size.
   - Copies and fills (OP_MEMCPY, OP_MEMZERO) and calls of the C library's mem* and str* functions are checked over
     the bytes they read and write: the library itself is not instrumented.
   - A frame slot whose address goes anywhere but a load or store of its own gets a redzone of 32 bytes after it,
     poisoned when the function starts and cleared when it returns (__asan_stack_rz, __asan_stack_clear).
   The calls are plain calls: each check costs a call (the run time's fast path is a few instructions); nothing is
   said where it is off. Vectorisation is off under -fsanitize=address (opt.c): vector accesses are not checked. */
#include "ir.h"
#include <stdlib.h>
#include <string.h>

static Obj *AO;

static u32 asan_callee(Func *f, const char *name)
{
    u32 sym = obj_named_sym(AO, intern_cstr(name));
    AO->syms[sym].global = 1;
    return ir_addr(f, sym, 0);
}

/* a call of name (args) made before the instruction at, or at the end of block blk when at is 0 */
static void asan_call(Func *f, u32 at, u32 blk, const char *name, u32 a0, u32 a1, u32 a2, u32 nargs)
{
    u32 args[3], saved = f->cur, c;
    args[0] = a0, args[1] = a1, args[2] = a2;
    f->cur = 0;
    c = ir_call(f, IT_VOID, asan_callee(f, name), args, nargs, nargs, 0);
    f->cur = saved;
    if (at) {
        f->ins[c].loc = f->ins[at].loc;
        ir_insert_before(f, at, c);
    } else
        ir_append(f, blk, c);
}

/* 1 if the address a is a frame slot or an object at a fixed offset: no check */
static int asan_fixed(Func *f, u32 a)
{
    Ins *i = &f->ins[ir_resolve(f, a)];
    return i->op == OP_SLOT || i->op == OP_ADDR || i->op == OP_TLS;
}

static void asan_access(Func *f, u32 v, u32 addr, u32 size, int store)
{
    static const char *const ld[] = {"__asan_load1", "__asan_load2", "__asan_load4", "__asan_load8", "__asan_load16"};
    static const char *const st[] = {"__asan_store1", "__asan_store2", "__asan_store4", "__asan_store8", "__asan_store16"};
    int k = size == 1 ? 0 : size == 2 ? 1 : size == 4 ? 2 : size == 8 ? 3 : size == 16 ? 4 : -1;
    if (asan_fixed(f, addr))
        return;
    if (k >= 0)
        asan_call(f, v, 0, store ? st[k] : ld[k], addr, 0, 0, 1);
    else
        asan_call(f, v, 0, store ? "__asan_storen" : "__asan_loadn", addr, ir_const(f, IT_I64, size), 0, 2);
}

/* the bytes the C library function called by v reads (1) and writes (2), checked before the call */
static void asan_libcall(Func *f, u32 v)
{
    Ins *i = &f->ins[v];
    Ins *c = &f->ins[ir_resolve(f, i->c)];
    const char *n;
    u32 *a = f->xargs + i->a;
    if (c->op != OP_ADDR || (i->flags & IF_ASM))
        return;
    n = intern_str(AO->syms[c->a].name);
    if ((!strcmp(n, "memcpy") || !strcmp(n, "memmove")) && i->b == 3) {
        asan_call(f, v, 0, "__asan_loadn", a[1], a[2], 0, 2);
        asan_call(f, v, 0, "__asan_storen", a[0], a[2], 0, 2);
    } else if (!strcmp(n, "memset") && i->b == 3) {
        asan_call(f, v, 0, "__asan_storen", a[0], a[2], 0, 2);
    } else if (!strcmp(n, "memcmp") && i->b == 3) {
        asan_call(f, v, 0, "__asan_loadn", a[0], a[2], 0, 2);
        asan_call(f, v, 0, "__asan_loadn", a[1], a[2], 0, 2);
    } else if ((!strcmp(n, "strlen") || !strcmp(n, "strdup") || !strcmp(n, "atoi") || !strcmp(n, "puts")) && i->b == 1) {
        asan_call(f, v, 0, "__asan_str", a[0], 0, 0, 1);
    } else if ((!strcmp(n, "strcmp") || !strcmp(n, "strstr") || !strcmp(n, "strchr")) && i->b == 2) {
        asan_call(f, v, 0, "__asan_str", a[0], 0, 0, 1);
        if (strcmp(n, "strchr"))
            asan_call(f, v, 0, "__asan_str", a[1], 0, 0, 1);
    } else if ((!strcmp(n, "strcpy") || !strcmp(n, "strcat")) && i->b == 2) {
        asan_call(f, v, 0, !strcmp(n, "strcpy") ? "__asan_strcpy" : "__asan_strcat", a[0], a[1], 0, 2);
    } else if ((!strcmp(n, "strncpy") || !strcmp(n, "snprintf") || !strcmp(n, "fgets")) && i->b >= 2) {
        asan_call(f, v, 0, "__asan_storen", a[0], a[1 + (strcmp(n, "strncpy") == 0)], 0, 2);
    }
}

void asan_instrument(Func *f, Obj *o)
{
    u32 b, v, k, n0 = f->nins, nslots = f->nslots;
    u8 *risky;
    if (!(opt_san & SAN_ADDRESS) || f->nblk < 2)
        return;
    AO = o;
    /* the slots whose address goes elsewhere than a load or store of their own */
    risky = (u8 *)xmalloc(nslots + 1);
    memset(risky, 0, nslots + 1);
    for (v = 1; v < n0; v++) {
        Ins *i = &f->ins[v];
        u32 n, j;
        if (!i->blk)
            continue;
        n = ir_opcount(f, v);
        for (j = 0; j < n; j++) {
            Ins *x = &f->ins[ir_resolve(f, *ir_opref(f, v, j))];
            if (x->op == OP_SLOT && x->a < nslots && !((i->op == OP_LOAD || i->op == OP_STORE) && j == 0))
                risky[x->a] = 1;
        }
    }
    for (b = 1; b < f->nblk; b++)
        for (v = f->blk[b].first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            if (v >= n0)
                continue; /* (a check just put in) */
            switch (i->op) {
            case OP_LOAD:
                asan_access(f, v, i->a, M_SIZE(i->mem), 0);
                break;
            case OP_STORE:
                asan_access(f, v, i->a, M_SIZE(i->mem), 1);
                break;
            case OP_MEMCPY:
                asan_call(f, v, 0, "__asan_loadn", i->b, ir_const(f, IT_I64, i->c), 0, 2);
                asan_call(f, v, 0, "__asan_storen", i->a, ir_const(f, IT_I64, i->c), 0, 2);
                break;
            case OP_MEMZERO:
                asan_call(f, v, 0, "__asan_storen", i->a, ir_const(f, IT_I64, i->c), 0, 2);
                break;
            case OP_CALL:
                asan_libcall(f, v);
                break;
            }
        }
    /* the redzones after the slots at risk: poisoned after the entry block's parameters, cleared at each return */
    for (k = 0; k < nslots; k++) {
        u32 usz = f->slots[k].size, at, tot;
        if (!risky[k] || !usz || usz > (1u << 24))
            continue;
        tot = ((usz + 31) & ~31u) + 32;
        f->slots[k].size = tot;
        if (f->slots[k].align < 32)
            f->slots[k].align = 32; /* (the shadow is a byte for each 8: the redzone starts in a granule of its own) */
        for (at = f->blk[1].first; at && f->ins[at].op == OP_PARAM; at = f->ins[at].next)
            ;
        if (at)
            asan_call(f, at, 0, "__asan_stack_rz", ir_slot_addr(f, k, 0), ir_const(f, IT_I64, usz),
                      ir_const(f, IT_I64, tot), 3);
        else
            asan_call(f, 0, 1, "__asan_stack_rz", ir_slot_addr(f, k, 0), ir_const(f, IT_I64, usz),
                      ir_const(f, IT_I64, tot), 3);
        for (b = 1; b < f->nblk; b++)
            if (f->blk[b].term == TERM_RET)
                asan_call(f, 0, b, "__asan_stack_clear", ir_slot_addr(f, k, 0), ir_const(f, IT_I64, tot), 0, 2);
    }
    free(risky);
}

/* A translator from decoded PTX to the Metal Shading Language: what metal.c gives to Metal's compiler, so that a
   kernel runs on the GPU of a Mac. The source is the same decoded instructions the interpreter runs (ptxexec.c),
   one statement per instruction: a register is a variable of 64 bits (as a Slot is), a constant slot is written
   out, and a slot that differs between threads (Fix) is the expression that computes it. Branches cannot be
   written as they are (the language has no goto): a function is a loop around a switch over the instructions that
   are branched to, and a branch sets where to go on; Metal's compiler makes a flow graph of that again.

   Addresses. A kernel's pointers are numbers, and four kinds of memory lie behind them; the top four bits say which:
     0  device memory: a host address inside the arena (metal.c), which the GPU sees as one buffer
     1  the thread's frames (LT): an offset in an array of the thread's own, in which the functions' frame memory
        is stacked (sp: where the running function's begins)
     2  the block's shared memory (ST): an offset in an array of the thread group
     3  the launch's parameters (PT): an offset in the buffer they were passed in, which cannot be written
   An access whose address is a frame or parameter slot itself is written as that access; the others go through
   mc_ld / mc_st, which look at the kind.

   What is not translated makes the whole kernel untranslated, and it then runs on the CPU as before (metal.c says
   so once): double precision (the language has none), the warp-synchronous instructions, calls through a pointer,
   recursion, alloca, 64-bit atom, printf and the mathematical functions the language lacks. A fault of a thread
   (a bad address, a trap) is noted in a word that metal.c reads after the launch; it ends that thread only.
   Arithmetic is IEEE single precision as Metal's compiler does it with fast math off; denormals are not flushed
   (the .ftz forms are computed as the plain ones), and the functions of the mathematical library are Metal's. */
#include "ptx.h"

#ifdef MC_METAL
#include <stdarg.h>

u8 *mc_metal_shadow(u8 *addr, u64 size); /* metal.c */

#define NOSLOT 0x7fffffff
#define A16(x) (((u32)(x) + 15U) & ~15U)

typedef struct Fn {
    McFunc *f;
    u32 need; /* bytes of the frame array it and what it calls use */
} Fn;

typedef struct Tr {
    char *p; /* the text */
    u64 n, cap;
    Fn *fn;
    int nfn, capfn;
    Fn *cur;
    Fix **fx; /* of the current function: the Fix of constant slot -1 - i, or 0 */
    u8 *wide; /* of the current function, per register: it may hold an address that is not of device memory (kinds()) */
    int check; /* accesses of device memory are checked against the arena's bounds */
    Gvar **gv; /* the variables in host memory the kernel names: it gets their copies in the arena (metal.c) */
    u8 **gsh;
    int ngv;
    int pcopy; /* the parameters are copied into the thread's frame memory, at pbase: their address is used as a number */
    u32 pbase;
    int failed;
    char why[240];
} Tr;

static char xb[32][160];
static int xi;
static char *xbuf(void)
{
    xi = (xi + 1) & 31;
    return xb[xi];
}

static void fail(Tr *t, const char *fmt, const char *arg, u64 v)
{
    if (!t->failed) {
        sprintf(t->why, fmt, arg ? arg : "", v);
        t->failed = 1;
    }
}

static void put(Tr *t, const char *s)
{
    u64 k = strlen(s);
    if (t->failed)
        return;
    if (t->n + k + 1 > t->cap) {
        u64 cap = t->cap ? t->cap * 2 : 1 << 16;
        char *q;
        while (cap < t->n + k + 1)
            cap *= 2;
        q = (char *)realloc(t->p, cap);
        if (!q) {
            fail(t, "out of memory%s", 0, 0);
            return;
        }
        t->p = q;
        t->cap = cap;
    }
    memcpy(t->p + t->n, s, k + 1);
    t->n += k;
}

static void putf(Tr *t, const char *fmt, ...)
{
    char b[1200];
    va_list ap;
    va_start(ap, fmt);
    vsprintf(b, fmt, ap);
    va_end(ap);
    put(t, b);
}

/* ---- slots as expressions ---- */

static Fix *fix_of(Tr *t, s32 s)
{
    McFunc *f = t->cur->f;
    if (s >= 0)
        return 0;
    if ((u32)(-1 - s) >= f->nconst) {
        fail(t, "internal error: a slot outside the frame%s (%ld)", 0, (u64)(s64)s);
        return 0;
    }
    return t->fx[-1 - s];
}

/* a constant that is an address in a variable of host memory is the same place in the variable's copy */
static u64 remap(Tr *t, u64 v)
{
    int i;
    for (i = 0; i < t->ngv; i++)
        if (v - (u64)t->gv[i]->addr < (t->gv[i]->size ? t->gv[i]->size : 1))
            return v - (u64)t->gv[i]->addr + (u64)t->gsh[i];
    return v;
}

/* the 64 bits of a slot */
static const char *U(Tr *t, s32 s)
{
    McFunc *f = t->cur->f;
    char *b = xbuf();
    Fix *x;
    static const char xyz[3] = {'x', 'y', 'z'};
    b[0] = '0';
    b[1] = 0;
    if (s == NOSLOT) {
        fail(t, "internal error: an operand that is not there%s", 0, 0);
        return b;
    }
    if (s >= 0) {
        if ((u32)s >= f->nreg)
            fail(t, "internal error: a register outside the frame%s (%ld)", 0, (u64)s);
        sprintf(b, "r%d", s);
        return b;
    }
    x = fix_of(t, s);
    if (t->failed)
        return b;
    if (!x) {
        sprintf(b, "0x%lxul", remap(t, f->ctemplate[f->nconst - 1 - (u32)(-1 - s)].u));
        return b;
    }
    switch (x->kind) {
    case FX_FRAME:
        sprintf(b, "(LT + (ulong)(sp + %luu))", x->off - (u64)f->nreg * 8);
        break;
    case FX_PARAM:
        if (t->pcopy)
            sprintf(b, "(LT + %luul)", t->pbase + x->off);
        else
            sprintf(b, "(PT + %luul)", x->off);
        break;
    case FX_TID_X:
    case FX_TID_Y:
    case FX_TID_Z:
        sprintf(b, "(ulong)c.tid.%c", xyz[x->kind - FX_TID_X]);
        break;
    case FX_NTID_X:
    case FX_NTID_Y:
    case FX_NTID_Z:
        sprintf(b, "(ulong)c.ntid.%c", xyz[x->kind - FX_NTID_X]);
        break;
    case FX_CTAID_X:
    case FX_CTAID_Y:
    case FX_CTAID_Z:
        sprintf(b, "(ulong)c.cta.%c", xyz[x->kind - FX_CTAID_X]);
        break;
    case FX_NCTAID_X:
    case FX_NCTAID_Y:
    case FX_NCTAID_Z:
        sprintf(b, "(ulong)c.ncta.%c", xyz[x->kind - FX_NCTAID_X]);
        break;
    case FX_LANEID:
        strcpy(b, "(ulong)(c.lin & 31u)");
        break;
    case FX_WARPID:
        strcpy(b, "(ulong)(c.lin >> 5)");
        break;
    case FX_NWARPID:
        strcpy(b, "(ulong)((c.ntid.x * c.ntid.y * c.ntid.z + 31u) >> 5)");
        break;
    case FX_NSMID:
        sprintf(b, "%dul", MC_DEV_NSM);
        break;
    case FX_LANEMASK_EQ:
        strcpy(b, "(ulong)(1u << (c.lin & 31u))");
        break;
    case FX_LANEMASK_LE:
        strcpy(b, "(ulong)(0xffffffffu >> (31u - (c.lin & 31u)))");
        break;
    case FX_LANEMASK_LT:
        strcpy(b, "(ulong)((1u << (c.lin & 31u)) - 1u)");
        break;
    case FX_LANEMASK_GE:
        strcpy(b, "(ulong)(0xffffffffu << (c.lin & 31u))");
        break;
    case FX_LANEMASK_GT:
        strcpy(b, "(ulong)~(0xffffffffu >> (31u - (c.lin & 31u)))");
        break;
    case FX_DYN_SMEM:
        strcpy(b, "(ulong)c.dynsh");
        break;
    case FX_TOTAL_SMEM:
        strcpy(b, "(ulong)c.totsh");
        break;
    case FX_ONE:
        strcpy(b, "1ul");
        break;
    default:
        strcpy(b, "0ul");
        break;
    }
    return b;
}

/* its low 32 bits */
static const char *W(Tr *t, s32 s)
{
    McFunc *f = t->cur->f;
    char *b = xbuf();
    if (s < 0 && s != NOSLOT && (u32)(-1 - s) < f->nconst && !t->fx[-1 - s]) {
        sprintf(b, "0x%xu", f->ctemplate[f->nconst - 1 - (u32)(-1 - s)].w);
        return b;
    }
    sprintf(b, "(uint)%s", U(t, s));
    return b;
}

/* the register an instruction sets */
static const char *D(Tr *t, s32 s)
{
    char *b = xbuf();
    if (s < 0 || s == NOSLOT || (u32)s >= t->cur->f->nreg) {
        fail(t, "internal error: a result that is no register%s (%ld)", 0, (u64)(s64)s);
        s = 0;
    }
    sprintf(b, "r%d", s);
    return b;
}

/* A statement from a pattern: $D the result's register; $A $B $C $E the operands' 64 bits, $a $b $c $e their low
   32; $X the instruction's aux, as a number. */
static void tm(Tr *t, Ins *ip, const char *p)
{
    char one[2];
    one[1] = 0;
    put(t, "        ");
    for (; *p && !t->failed; p++) {
        if (*p != '$') {
            one[0] = *p;
            put(t, one);
            continue;
        }
        p++;
        switch (*p) {
        case 'D':
            put(t, D(t, ip->d));
            break;
        case 'A':
            put(t, U(t, ip->a));
            break;
        case 'B':
            put(t, U(t, ip->b));
            break;
        case 'C':
            put(t, U(t, ip->c));
            break;
        case 'E':
            put(t, U(t, ip->e));
            break;
        case 'a':
            put(t, W(t, ip->a));
            break;
        case 'b':
            put(t, W(t, ip->b));
            break;
        case 'c':
            put(t, W(t, ip->c));
            break;
        case 'e':
            put(t, W(t, ip->e));
            break;
        case 'X':
            putf(t, "%uu", (unsigned)ip->aux);
            break;
        }
    }
    put(t, "\n");
}

static const struct {
    u16 op;
    const char *t;
} simple[] = {
    {OP_NOP, ";"},
    {OP_MOV, "$D = $A;"},
    {OP_MOV32, "$D = (ulong)$a;"},
    {OP_ZX8, "$D = (ulong)($a & 0xffu);"},
    {OP_ZX16, "$D = (ulong)($a & 0xffffu);"},
    {OP_SX8_32, "$D = (ulong)(uint)(int)(char)$a;"},
    {OP_SX16_32, "$D = (ulong)(uint)(int)(short)$a;"},
    {OP_SX8_64, "$D = (ulong)(long)(char)$a;"},
    {OP_SX16_64, "$D = (ulong)(long)(short)$a;"},
    {OP_SX32_64, "$D = (ulong)(long)(int)$a;"},
    {OP_PNOT, "$D = (ulong)(($a ^ 1u) & 1u);"},
    {OP_PAND, "$D = (ulong)($a & $b & 1u);"},
    {OP_POR, "$D = (ulong)(($a | $b) & 1u);"},
    {OP_PXOR, "$D = (ulong)(($a ^ $b) & 1u);"},
    {OP_ADD32, "$D = (ulong)($a + $b);"},
    {OP_SUB32, "$D = (ulong)($a - $b);"},
    {OP_MUL32, "$D = (ulong)($a * $b);"},
    {OP_MULHIU32, "$D = ((ulong)$a * (ulong)$b) >> 32;"},
    {OP_MULHIS32, "$D = (ulong)(uint)((ulong)((long)(int)$a * (long)(int)$b) >> 32);"},
    {OP_MULWU32, "$D = (ulong)$a * (ulong)$b;"},
    {OP_MULWS32, "$D = (ulong)((long)(int)$a * (long)(int)$b);"},
    {OP_MAD32, "$D = (ulong)($a * $b + $c);"},
    {OP_MADHIU32, "$D = (ulong)((uint)(((ulong)$a * (ulong)$b) >> 32) + $c);"},
    {OP_MADHIS32, "$D = (ulong)((uint)((ulong)((long)(int)$a * (long)(int)$b) >> 32) + $c);"},
    {OP_MADWU32, "$D = (ulong)$a * (ulong)$b + $C;"},
    {OP_MADWS32, "$D = (ulong)((long)(int)$a * (long)(int)$b) + $C;"},
    {OP_MUL24, "$D = (ulong)mc_mul24($a, $b, $X, 0u);"},
    {OP_MUL24HIU, "$D = (ulong)mc_mul24($a, $b, $X, 1u);"},
    {OP_MUL24HIS, "$D = (ulong)mc_mul24($a, $b, $X, 1u);"},
    {OP_DIVU32, "$D = $b != 0u ? (ulong)($a / $b) : 0xfffffffful;"},
    {OP_DIVS32, "$D = $b == 0u ? 0xfffffffful : $b == 0xffffffffu ? (ulong)(0u - $a) : (ulong)(uint)((int)$a / (int)$b);"},
    {OP_REMU32, "$D = $b != 0u ? (ulong)($a % $b) : (ulong)$a;"},
    {OP_REMS32, "$D = $b == 0u ? (ulong)$a : $b == 0xffffffffu ? 0ul : (ulong)(uint)((int)$a % (int)$b);"},
    {OP_ABS32, "$D = (int)$a < 0 ? (ulong)(0u - $a) : (ulong)$a;"},
    {OP_NEG32, "$D = (ulong)(0u - $a);"},
    {OP_MINU32, "$D = $a < $b ? (ulong)$a : (ulong)$b;"},
    {OP_MINS32, "$D = (int)$a < (int)$b ? (ulong)$a : (ulong)$b;"},
    {OP_MAXU32, "$D = $a > $b ? (ulong)$a : (ulong)$b;"},
    {OP_MAXS32, "$D = (int)$a > (int)$b ? (ulong)$a : (ulong)$b;"},
    {OP_POPC32, "$D = (ulong)popcount($a);"},
    {OP_CLZ32, "$D = (ulong)mc_clz32($a);"},
    {OP_BFINDU32, "$D = (ulong)mc_bfind32($a, 0u, $X);"},
    {OP_BFINDS32, "$D = (ulong)mc_bfind32($a, 1u, $X);"},
    {OP_BREV32, "$D = (ulong)reverse_bits($a);"},
    {OP_BFEU32, "$D = (ulong)(uint)mc_bfe((ulong)$a, $b, $c, 31u, 0u);"},
    {OP_BFES32, "$D = (ulong)(uint)mc_bfe((ulong)$a, $b, $c, 31u, 1u);"},
    {OP_BFI32, "$D = (ulong)(uint)mc_bfi((ulong)$a, (ulong)$b, $c, $e, 31u);"},
    {OP_SHL32, "$D = $b >= 32u ? 0ul : (ulong)($a << $b);"},
    {OP_SHRU32, "$D = $b >= 32u ? 0ul : (ulong)($a >> $b);"},
    {OP_SHRS32, "$D = (ulong)(uint)((int)$a >> ($b >= 32u ? 31u : $b));"},
    {OP_AND32, "$D = (ulong)($a & $b);"},
    {OP_OR32, "$D = (ulong)($a | $b);"},
    {OP_XOR32, "$D = (ulong)($a ^ $b);"},
    {OP_NOT32, "$D = (ulong)~$a;"},
    {OP_CNOT32, "$D = (ulong)($a == 0u);"},
    {OP_SHFL, "$D = (ulong)mc_shf($a, $b, $c, $X, 0u);"},
    {OP_SHFR, "$D = (ulong)mc_shf($a, $b, $c, $X, 1u);"},
    {OP_PRMT, "$D = (ulong)mc_prmt($a, $b, $c, $X);"},
    {OP_ADDCC32, "{ ulong t_ = (ulong)$a + (ulong)$b; $D = (ulong)(uint)t_; c.cf = (uint)(t_ >> 32); }"},
    {OP_ADDC32, "{ ulong t_ = (ulong)$a + (ulong)$b + (ulong)c.cf; $D = (ulong)(uint)t_; if ($X != 0u) c.cf = (uint)(t_ >> 32); }"},
    {OP_SUBCC32, "{ ulong t_ = (ulong)$a - (ulong)$b; $D = (ulong)(uint)t_; c.cf = (uint)(t_ >> 32) & 1u; }"},
    {OP_SUBC32, "{ ulong t_ = (ulong)$a - (ulong)$b - (ulong)c.cf; $D = (ulong)(uint)t_; if ($X != 0u) c.cf = (uint)(t_ >> 32) & 1u; }"},
    {OP_SADU32, "$D = (ulong)($c + ($a < $b ? $b - $a : $a - $b));"},
    {OP_SADS32, "$D = (ulong)($c + ((int)$a < (int)$b ? $b - $a : $a - $b));"},
    {OP_DP4A, "$D = (ulong)mc_dp4a($a, $b, $c, $X);"},
    {OP_DP2A, "$D = (ulong)mc_dp2a($a, $b, $c, $X);"},
    {OP_FNS, "$D = (ulong)mc_fns($a, $b, (int)$c);"},
    {OP_SZEXT, "$D = (ulong)mc_szext($a, $b, $X & 1u, $X & 2u);"},
    {OP_BMSK, "$D = (ulong)mc_bmsk($a, $b, $X & 1u);"},
    {OP_LOP3, "$D = (ulong)mc_lop3($a, $b, $c, $X);"},
    {OP_ADDSAT32, "{ long t_ = (long)(int)$a + (long)(int)$b; $D = (ulong)(uint)(int)(t_ > 2147483647l ? 2147483647l : t_ < -2147483648l ? -2147483648l : t_); }"},
    {OP_SUBSAT32, "{ long t_ = (long)(int)$a - (long)(int)$b; $D = (ulong)(uint)(int)(t_ > 2147483647l ? 2147483647l : t_ < -2147483648l ? -2147483648l : t_); }"},
    {OP_ADD64, "$D = $A + $B;"},
    {OP_SUB64, "$D = $A - $B;"},
    {OP_MUL64, "$D = $A * $B;"},
    {OP_MULHIU64, "$D = mc_umulh($A, $B);"},
    {OP_MULHIS64, "$D = mc_smulh($A, $B);"},
    {OP_MAD64, "$D = $A * $B + $C;"},
    {OP_MADHIU64, "$D = mc_umulh($A, $B) + $C;"},
    {OP_MADHIS64, "$D = mc_smulh($A, $B) + $C;"},
    {OP_DIVU64, "$D = $B != 0ul ? $A / $B : ~0ul;"},
    {OP_DIVS64, "$D = $B == 0ul ? ~0ul : $B == ~0ul ? 0ul - $A : (ulong)((long)$A / (long)$B);"},
    {OP_REMU64, "$D = $B != 0ul ? $A % $B : $A;"},
    {OP_REMS64, "$D = $B == 0ul ? $A : $B == ~0ul ? 0ul : (ulong)((long)$A % (long)$B);"},
    {OP_ABS64, "$D = (long)$A < 0l ? 0ul - $A : $A;"},
    {OP_NEG64, "$D = 0ul - $A;"},
    {OP_MINU64, "$D = $A < $B ? $A : $B;"},
    {OP_MINS64, "$D = (long)$A < (long)$B ? $A : $B;"},
    {OP_MAXU64, "$D = $A > $B ? $A : $B;"},
    {OP_MAXS64, "$D = (long)$A > (long)$B ? $A : $B;"},
    {OP_POPC64, "$D = (ulong)(popcount((uint)$A) + popcount((uint)($A >> 32)));"},
    {OP_CLZ64, "$D = (ulong)mc_clz64($A);"},
    {OP_BFINDU64, "$D = (ulong)mc_bfind64($A, 0u, $X);"},
    {OP_BFINDS64, "$D = (ulong)mc_bfind64($A, 1u, $X);"},
    {OP_BREV64, "$D = (ulong)reverse_bits((uint)$A) << 32 | (ulong)reverse_bits((uint)($A >> 32));"},
    {OP_BFEU64, "$D = mc_bfe($A, $b, $c, 63u, 0u);"},
    {OP_BFES64, "$D = mc_bfe($A, $b, $c, 63u, 1u);"},
    {OP_BFI64, "$D = mc_bfi($A, $B, $c, $e, 63u);"},
    {OP_SHL64, "$D = $b >= 64u ? 0ul : $A << $b;"},
    {OP_SHRU64, "$D = $b >= 64u ? 0ul : $A >> $b;"},
    {OP_SHRS64, "$D = (ulong)((long)$A >> ($b >= 64u ? 63u : $b));"},
    {OP_AND64, "$D = $A & $B;"},
    {OP_OR64, "$D = $A | $B;"},
    {OP_XOR64, "$D = $A ^ $B;"},
    {OP_NOT64, "$D = ~$A;"},
    {OP_CNOT64, "$D = (ulong)($A == 0ul);"},
    {OP_ADDCC64, "{ ulong t_ = $A + $B; c.cf = (uint)(t_ < $A); $D = t_; }"},
    {OP_ADDC64, "{ ulong a_ = $A, t_ = a_ + $B, u_ = t_ + (ulong)c.cf; uint k_ = (uint)(t_ < a_) | (uint)(u_ < t_); $D = u_; if ($X != 0u) c.cf = k_; }"},
    {OP_SUBCC64, "{ ulong a_ = $A, b_ = $B; c.cf = (uint)(a_ < b_); $D = a_ - b_; }"},
    {OP_SUBC64, "{ ulong a_ = $A, b_ = $B, t_ = a_ - b_, u_ = t_ - (ulong)c.cf; uint k_ = (uint)(a_ < b_) | (uint)(t_ < (ulong)c.cf); $D = u_; if ($X != 0u) c.cf = k_; }"},
    {OP_SADU64, "$D = $C + ($A < $B ? $B - $A : $A - $B);"},
    {OP_SADS64, "$D = $C + ((long)$A < (long)$B ? $B - $A : $A - $B);"},
    {OP_SELP, "$D = $c != 0u ? $A : $B;"},
    {OP_SELP32, "$D = $c != 0u ? (ulong)$a : (ulong)$b;"},
    {OP_SLCT_S32, "$D = (int)$c >= 0 ? $A : $B;"},
    {OP_SLCT_F32, "$D = F($C) >= 0.0f ? $A : $B;"},
    {OP_SLCT_F32FTZ, "$D = (($c & 0x7f800000u) == 0u || F($C) >= 0.0f) ? $A : $B;"},
    {OP_FADD32, "$D = FB(F($A) + F($B));"},
    {OP_FSUB32, "$D = FB(F($A) - F($B));"},
    {OP_FMUL32, "$D = FB(F($A) * F($B));"},
    {OP_FDIV32, "$D = FB(F($A) / F($B));"},
    {OP_FMA32, "$D = FB(fma(F($A), F($B), F($C)));"},
    {OP_FADD32Z, "$D = FB(F($A) + F($B));"},
    {OP_FSUB32Z, "$D = FB(F($A) - F($B));"},
    {OP_FMUL32Z, "$D = FB(F($A) * F($B));"},
    {OP_FDIV32Z, "$D = FB(F($A) / F($B));"},
    {OP_FMA32Z, "$D = FB(fma(F($A), F($B), F($C)));"},
    {OP_FMIN32, "$D = (ulong)mc_fminmax($a, $b, 0u);"},
    {OP_FMAX32, "$D = (ulong)mc_fminmax($a, $b, 1u);"},
    {OP_FABS32, "$D = (ulong)($a & 0x7fffffffu);"},
    {OP_FNEG32, "$D = (ulong)($a ^ 0x80000000u);"},
    {OP_FSQRT32, "$D = FB(sqrt(F($A)));"},
    {OP_FRSQRT32, "$D = FB(rsqrt(F($A)));"},
    {OP_FRCP32, "$D = FB(1.0f / F($A));"},
    {OP_CVT_F32_S32, "$D = FB((float)(int)$a);"},
    {OP_CVT_F32_U32, "$D = FB((float)$a);"},
    {OP_CVT_F32_S64, "$D = FB((float)(long)$A);"},
    {OP_CVT_F32_U64, "$D = FB((float)$A);"},
    {OP_CVT_S32_F32Z, "$D = (ulong)mc_f2s32(F($A));"},
    {OP_CVT_U32_F32Z, "$D = (ulong)mc_f2u32(F($A));"},
    {OP_CVT_S64_F32Z, "$D = mc_f2s64(F($A));"},
    {OP_CVT_F32_F16, "$D = FB((float)as_type<half>((ushort)$a));"},
    {OP_CVT_F16_F32, "$D = (ulong)as_type<ushort>((half)F($A));"},
    {OP_CVTA_TO_SHARED, "$D = ($A >> 60) == 2ul ? $A & 0xfffffffful : $A;"},
    {OP_CVTA_SHARED, "$D = $A < (ulong)c.shsz ? $A | ST : $A;"},
    {0, 0}};

/* ---- memory ---- */

static const char *const ld_type[9] = {"uchar", "uchar", "uchar", "ushort", "ushort", "ushort", "uint", "uint", "ulong"};
static const char *const ld_wrap[9] = {"(ulong)", "(ulong)(uint)(int)(char)", "(ulong)(long)(char)", "(ulong)", "(ulong)(uint)(int)(short)",
                                       "(ulong)(long)(short)", "(ulong)", "(ulong)(long)(int)", ""};
static const int ld_size[9] = {1, 1, 1, 2, 2, 2, 4, 4, 8};

/* the address RA + c of a memory instruction, as an expression; shared: of the shared space */
static const char *addr(Tr *t, s32 a, s32 c, int shared)
{
    char *b = xbuf();
    const char *u = U(t, a);
    if (c)
        sprintf(b, "(%s + 0x%lxul)", u, (u64)(s64)c);
    else
        strcpy(b, u);
    if (shared) {
        char *s = xbuf();
        sprintf(s, "mc_sea(c, %s)", b);
        return s;
    }
    return b;
}

/* the object of n bytes and type ty at RA + c: an lvalue when the slot is a frame's or a parameter's place itself
   (0 otherwise, and for a parameter when it is to be written) */
static const char *direct(Tr *t, s32 a, s32 c, const char *ty, int write, int shared)
{
    Fix *x = shared ? 0 : fix_of(t, a);
    char *b;
    if (!x || (x->kind != FX_FRAME && x->kind != FX_PARAM) || (x->kind == FX_PARAM && write && !t->pcopy))
        return 0;
    b = xbuf();
    if (x->kind == FX_PARAM && t->pcopy)
        sprintf(b, "*(thread A_%s *)(c.L + %luu)", ty, t->pbase + x->off + (u64)(s64)c);
    else if (x->kind == FX_FRAME)
        sprintf(b, "*(thread A_%s *)(c.L + (sp + %luu))", ty, x->off - (u64)t->cur->f->nreg * 8 + (u64)(s64)c);
    else
        sprintf(b, "*(constant A_%s *)(c.P + %luu)", ty, x->off + (u64)(s64)c);
    return b;
}

/* "d" if the address in slot a can only be one of device memory: the access then does not ask what kind it is */
static const char *dev(Tr *t, s32 a, int shared)
{
    if (shared || a == NOSLOT)
        return "";
    if (a >= 0)
        return (u32)a < t->cur->f->nreg && !t->wide[a] ? "d" : "";
    return fix_of(t, a) ? "" : "d";
}

static void load(Tr *t, Ins *ip, int k, int shared)
{
    const char *d = direct(t, ip->a, ip->c, ld_type[k], 0, shared);
    if (d)
        putf(t, "        %s = %s(%s);\n", D(t, ip->d), ld_wrap[k], d);
    else
        putf(t, "        %s = %smc_ld%s%d(c, %s);\n", D(t, ip->d), ld_wrap[k], dev(t, ip->a, shared), ld_size[k], addr(t, ip->a, ip->c, shared));
}

static void store(Tr *t, Ins *ip, int size, int shared)
{
    static const char *const ty[9] = {0, "uchar", "ushort", 0, "uint", 0, 0, 0, "ulong"};
    const char *d = direct(t, ip->a, ip->c, ty[size], 1, shared);
    if (d)
        putf(t, "        %s = (%s)%s;\n", d, ty[size], U(t, ip->b));
    else
        putf(t, "        mc_st%s%d(c, %s, (%s)%s);\n", dev(t, ip->a, shared), size, addr(t, ip->a, ip->c, shared), ty[size], U(t, ip->b));
}

/* ---- conversions (OP_CVT: ptxops.c, cvt_do) ---- */

static int is_int(int ty) { return ty >= T_B8 && ty <= T_S64; }
static int is_sint(int ty) { return ty >= T_S8 && ty <= T_S64; }

static void cvt(Tr *t, Ins *ip)
{
    u32 spec = (u32)ip->e;
    int dt = (int)(spec & 31), st = (int)(spec >> 5 & 31), rm = (int)(spec >> 10 & 7), irnd = (int)(spec >> 13 & 1);
    int sat = (int)(spec >> 15 & 1), relu = (int)(spec >> 16 & 1), satf = (int)(spec >> 17 & 1);
    int rbc = (int)(spec >> 19 & 3), two = (int)(spec >> 22 & 1), rb = rbc == 0 ? 8 : rbc == 1 ? 16 : rbc == 2 ? 32 : 64;
    int sb = mc_tbits(st), db = mc_tbits(dt);
    const char *d = D(t, ip->d), *a = U(t, ip->a);
    if (two || relu || satf)
        goto no;
    if (is_int(dt) && is_int(st) && sat)
        putf(t, "        %s = mc_sati(mc_ext(%s, %du, %du), %du, %du, %du, %du);\n", d, a, sb, is_sint(st), is_sint(st), db, is_sint(dt), rb);
    else if (is_int(dt) && st == T_F32 && irnd)
        putf(t, "        %s = mc_cvtfi(F(%s), %du, %du, %du, %du);\n", d, a, rm, db, is_sint(dt), rb);
    else if (dt == T_F32 && is_int(st) && rm == MC_RN)
        putf(t, "        %s = FB(%smc_ext(%s, %du, %du));\n", d, is_sint(st) ? "(float)(long)" : "(float)", a, sb, is_sint(st));
    else if (dt == T_F32 && st == T_F32)
        putf(t, "        %s = (ulong)mc_cvtff(F(%s), %du, %du, %du);\n", d, a, rm, irnd, sat);
    else if (dt == T_F32 && st == T_F16 && !irnd && !sat)
        putf(t, "        %s = FB((float)as_type<half>((ushort)%s));\n", d, a);
    else if (dt == T_F16 && st == T_F32 && rm == MC_RN && !irnd && !sat)
        putf(t, "        %s = (ulong)as_type<ushort>((half)F(%s));\n", d, a);
    else
        goto no;
    return;
no:
    fail(t, "a conversion that is not translated%s (cvt, specification 0x%lx)", 0, spec);
}

/* ---- calls ---- */

static McFunc *callee(McFunc *f, Ins *ip)
{
    McFunc *g = (McFunc *)((u64)(u32)f->xtra[ip->a] | (u64)(u32)f->xtra[ip->a + 1] << 32);
    return g;
}

static int fn_index(Tr *t, McFunc *g)
{
    int i;
    for (i = 0; i < t->nfn; i++)
        if (t->fn[i].f == g)
            return i;
    return -1;
}

/* the low n bytes (n <= 8) of an item of a call: a register, or a place in the caller's frame memory */
static const char *item_get(Tr *t, s32 *it, u32 n)
{
    char *b = xbuf();
    if (n > 8)
        n = 8;
    if (it[0]) {
        static const char *const ty[9] = {0, "uchar", "ushort", 0, "uint", 0, 0, 0, "ulong"};
        if (n == 1 || n == 2 || n == 4 || n == 8)
            sprintf(b, "(ulong)(*(thread A_%s *)(c.L + (sp + %uu)))", ty[n], (u32)it[1]);
        else
            sprintf(b, "mc_ldn(c, LT + (ulong)(sp + %uu), %uu)", (u32)it[1], n);
    } else if (n >= 8)
        strcpy(b, U(t, it[1]));
    else
        sprintf(b, "(%s & 0x%lxul)", U(t, it[1]), ((u64)1 << (8 * n)) - 1);
    return b;
}

/* v into an item: a register is set whole, of a place in memory n bytes */
static void item_put(Tr *t, s32 *it, const char *v, u32 n)
{
    if (n > 8)
        n = 8;
    if (it[0] && (n == 1 || n == 2 || n == 4 || n == 8)) {
        static const char *const ty[9] = {0, "uchar", "ushort", 0, "uint", 0, 0, 0, "ulong"};
        putf(t, "        *(thread A_%s *)(c.L + (sp + %uu)) = (%s)%s;\n", ty[n], (u32)it[1], ty[n], v);
    } else if (it[0])
        putf(t, "        mc_stn(c, LT + (ulong)(sp + %uu), %s, %uu);\n", (u32)it[1], v, n);
    else if (n >= 8)
        putf(t, "        %s = %s;\n", D(t, it[1]), v);
    else
        putf(t, "        %s = %s & 0x%lxul;\n", D(t, it[1]), v, ((u64)1 << (8 * n)) - 1);
}

static void call(Tr *t, Ins *ip)
{
    McFunc *f = t->cur->f, *g = callee(f, ip);
    s32 *x = f->xtra + ip->a, *rets = x + 4, *args, *it;
    int nr = x[2], na = x[3], i, gi;
    u32 spc = A16(f->mem_bytes);
    args = rets + 3 * nr;
    if (g && g->alias)
        g = g->alias;
    gi = g ? fn_index(t, g) : -1;
    if (gi < 0 || g->nparams != na || g->nrets != nr) {
        fail(t, "internal error: the call of %s", g ? g->name : "?", 0);
        return;
    }
    put(t, "        {\n");
    for (i = 0; i < nr; i++)
        if (g->rets[i].isreg)
            putf(t, "        ulong o%d_ = 0ul;\n", i);
    /* what the function takes in its frame memory is put there */
    for (i = 0, it = args; i < na; i++, it += 3) {
        Param *q = &g->params[i];
        u32 n = q->size < (u32)it[2] ? q->size : (u32)it[2];
        if (q->isreg)
            continue;
        if (it[0])
            putf(t, "        mc_cpy(c, LT + (ulong)(sp + %uu), LT + (ulong)(sp + %uu), %uul);\n", spc + q->off, (u32)it[1], n);
        else
            putf(t, "        mc_stn(c, LT + (ulong)(sp + %uu), %s, %uu);\n", spc + q->off, U(t, it[1]), n > 8 ? 8 : n);
    }
    putf(t, "        f%d(c, sp + %uu", gi, spc);
    for (i = 0, it = args; i < na; i++, it += 3) {
        Param *q = &g->params[i];
        if (q->isreg)
            putf(t, ", %s", item_get(t, it, q->size < (u32)it[2] ? q->size : (u32)it[2]));
    }
    for (i = 0; i < nr; i++)
        if (g->rets[i].isreg)
            putf(t, ", o%d_", i);
    put(t, ");\n        if (c.dead != 0u) return;\n");
    for (i = 0, it = rets; i < nr; i++, it += 3) {
        Param *q = &g->rets[i];
        u32 n = q->size < (u32)it[2] ? q->size : (u32)it[2];
        char v[64];
        if (q->isreg) {
            sprintf(v, "o%d_", i);
            item_put(t, it, v, n);
        } else if (it[0])
            putf(t, "        mc_cpy(c, LT + (ulong)(sp + %uu), LT + (ulong)(sp + %uu), %uul);\n", (u32)it[1], spc + q->off, n);
        else {
            sprintf(v, "mc_ldn(c, LT + (ulong)(sp + %uu), %uu)", spc + q->off, n > 8 ? 8 : n);
            item_put(t, it, v, 8);
        }
    }
    put(t, "        }\n");
}

/* a call of one of the engine's own functions (ptxops.c, mc_builtin_call) */
static void callb(Tr *t, Ins *ip)
{
    static const struct {
        int id, nargs;
        const char *name;
    } m[] = {{BF_SIN, 1, "sin"}, {BF_COS, 1, "cos"}, {BF_TAN, 1, "tan"}, {BF_ASIN, 1, "asin"}, {BF_ACOS, 1, "acos"},
             {BF_ATAN, 1, "atan"}, {BF_SINH, 1, "sinh"}, {BF_COSH, 1, "cosh"}, {BF_TANH, 1, "tanh"}, {BF_EXP, 1, "exp"},
             {BF_EXP2, 1, "exp2"}, {BF_EXP10, 1, "exp10"}, {BF_LOG, 1, "log"}, {BF_LOG2, 1, "log2"}, {BF_LOG10, 1, "log10"},
             {BF_SQRT, 1, "sqrt"}, {BF_RSQRT, 1, "rsqrt"}, {BF_FLOOR, 1, "floor"}, {BF_CEIL, 1, "ceil"}, {BF_TRUNC, 1, "trunc"},
             {BF_ROUND, 1, "round"}, {BF_RINT, 1, "rint"}, {BF_FABS, 1, "fabs"}, {BF_SINPI, 1, "sinpi"}, {BF_COSPI, 1, "cospi"},
             {BF_ASINH, 1, "asinh"}, {BF_ACOSH, 1, "acosh"}, {BF_ATANH, 1, "atanh"}, {BF_POW, 2, "pow"}, {BF_ATAN2, 2, "atan2"},
             {BF_FMOD, 2, "fmod"}, {BF_FMIN, 2, "fmin"}, {BF_FMAX, 2, "fmax"}, {BF_COPYSIGN, 2, "copysign"}, {BF_FMA, 3, "fma"},
             /* (not in Metal's library: ours, in the prelude) */
             {BF_ERF, 1, "mc_erf"}, {BF_EXPM1, 1, "mc_expm1"}, {BF_LOG1P, 1, "mc_log1p"}, {BF_CBRT, 1, "mc_cbrt"}, {BF_HYPOT, 2, "mc_hypot"},
             {BF_FDIM, 2, "mc_fdim"}, {-1, 0, 0}};
    McFunc *f = t->cur->f;
    s32 *x = f->xtra + ip->a, *rets = x + 4, *args;
    int nr = x[2], na = x[3], single = ip->aux & 1, fn = ip->aux >> 1, i;
    const char *a[5];
    char v[700];
    args = rets + 3 * nr;
    for (i = 0; i < 5; i++)
        a[i] = i < na ? item_get(t, args + 3 * i, (u32)args[3 * i + 2]) : "0ul";
    v[0] = 0;
    for (i = 0; m[i].name; i++)
        if (m[i].id == fn)
            break;
    if (m[i].name) {
        if (!single) {
            fail(t, "double precision (the function %s) is not in the Metal Shading Language%s", m[i].name, 0);
            return;
        }
        if (m[i].nargs == 1)
            sprintf(v, "FB(%s(F(%s)))", m[i].name, a[0]);
        else if (m[i].nargs == 2)
            sprintf(v, "FB(%s(F(%s), F(%s)))", m[i].name, a[0], a[1]);
        else
            sprintf(v, "FB(%s(F(%s), F(%s), F(%s)))", m[i].name, a[0], a[1], a[2]);
    } else
        switch (fn) {
        case BF_LDEXP:
            if (!single)
                goto no;
            sprintf(v, "FB(ldexp(F(%s), (int)(uint)%s))", a[0], a[1]);
            break;
        case BF_NAN:
            strcpy(v, single ? "0x7fc00000ul" : "0x7ff8000000000000ul");
            break;
        case BF_ISNAN:
            sprintf(v, single ? "(ulong)((%s & 0x7ffffffful) > 0x7f800000ul)" : "(ulong)((%s & 0x7ffffffffffffffful) > 0x7ff0000000000000ul)", a[0]);
            break;
        case BF_ISINF:
            sprintf(v, single ? "(ulong)((%s & 0x7ffffffful) == 0x7f800000ul)" : "(ulong)((%s & 0x7ffffffffffffffful) == 0x7ff0000000000000ul)", a[0]);
            break;
        case BF_ISFINITE:
            sprintf(v, single ? "(ulong)((%s & 0x7f800000ul) != 0x7f800000ul)" : "(ulong)((%s & 0x7ff0000000000000ul) != 0x7ff0000000000000ul)", a[0]);
            break;
        case BF_SIGNBIT:
            sprintf(v, single ? "((%s >> 31) & 1ul)" : "(%s >> 63)", a[0]);
            break;
        case BF_MEMCPY:
            sprintf(v, "mc_cpy(c, %s, %s, %s)", a[0], a[1], a[2]);
            break;
        case BF_MEMMOVE:
            sprintf(v, "mc_mov(c, %s, %s, %s)", a[0], a[1], a[2]);
            break;
        case BF_MEMSET:
            sprintf(v, "mc_set(c, %s, (uint)%s, %s)", a[0], a[1], a[2]);
            break;
        case BF_BZERO:
            sprintf(v, "mc_set(c, %s, 0u, %s)", a[0], a[1]);
            break;
        case BF_ASSERT:
            put(t, "        mc_fault(c, 4u);\n        return;\n");
            return;
        default:
            goto no;
        }
    if (nr > 0) {
        putf(t, "        { ulong v_ = %s;\n", v);
        item_put(t, rets, "v_", (u32)rets[2]);
        put(t, "        }\n");
    } else
        putf(t, "        %s;\n", v);
    return;
no:
    fail(t, "a call of a function of the run time that is not translated%s (number %lu)", 0, (u64)fn);
}

/* ---- a function ---- */

/* Which registers of f may hold an address that is not of device memory (a frame's, the shared memory's, a
   parameter's): wide[r]. Such an address is 64 bits wide and comes from a slot that is one, from cvta, from memory
   that is not the device's, from a call, or from a register that may hold one; every register is taken as one value
   for the whole function, and a field of an instruction that is no slot but looks like one counts as one (more
   registers are then marked than need be, never fewer). What is computed in 32 bits or as a float is never one. */
static int narrow(u32 op)
{
    if (op >= OP_ADD32 && op <= OP_SUBSAT32)
        return op != OP_MULWU32 && op != OP_MULWS32 && op != OP_MADWU32 && op != OP_MADWS32;
    if (op >= OP_SETP_U32 && op < OP_SETP_END)
        return 1;
    if (op >= OP_FADD32 && op <= OP_FRCP32)
        return 1;
    if (op >= OP_LD8 && op <= OP_LD32)
        return 1;
    if (op >= OP_LD8_S && op <= OP_LD32_S)
        return 1;
    switch (op) {
    case OP_MOV32:
    case OP_ZX8:
    case OP_ZX16:
    case OP_SX8_32:
    case OP_SX16_32:
    case OP_PNOT:
    case OP_PAND:
    case OP_POR:
    case OP_PXOR:
    case OP_SELP32:
    case OP_TESTP:
    case OP_CVT_F32_S32:
    case OP_CVT_F32_U32:
    case OP_CVT_F32_S64:
    case OP_CVT_F32_U64:
    case OP_CVT_S32_F32Z:
    case OP_CVT_U32_F32Z:
    case OP_CVT_F32_F16:
    case OP_CVT_F16_F32:
    case OP_POPC64:
    case OP_CLZ64:
    case OP_CNOT64:
    case OP_ISSPACEP:
    case OP_CVTA_TO_SHARED:
        return 1;
    }
    return 0;
}

static void kinds(Tr *t, McFunc *f, int entry)
{
    u32 i, k;
    int j, again = 1;
    u8 *w = t->wide;
    for (j = 0; j < f->nparams; j++)
        if (f->params[j].isreg && f->params[j].slot >= 0 && (u32)f->params[j].slot < f->nreg)
            w[f->params[j].slot] = 1;
    (void)entry;
#define SRC(s) ((s) >= 0 ? ((u32)(s) < f->nreg && w[s]) : ((s) != NOSLOT && (u32)(-1 - (s)) < f->nconst && t->fx[-1 - (s)] && \
                (t->fx[-1 - (s)]->kind == FX_FRAME || t->fx[-1 - (s)]->kind == FX_PARAM)))
#define MARK(s) \
    if ((s) >= 0 && (u32)(s) < f->nreg && !w[s]) \
        w[s] = 1, again = 1
    while (again) {
        again = 0;
        for (i = 0; i < f->ncode; i++) {
            Ins *ip = &f->code[i];
            s32 *x;
            if (narrow(ip->op))
                continue;
            switch (ip->op) {
            case OP_CALL:
            case OP_CALLB:
            case OP_CALLI:
                x = f->xtra + ip->a;
                for (j = 0; j < x[2]; j++)
                    if (!x[4 + 3 * j])
                        MARK(x[5 + 3 * j]);
                break;
            case OP_LDV:
            case OP_LDV_S:
                x = f->xtra + ip->e;
                if ((ip->aux >> 4) == 8 && (SRC(ip->a) || ip->op == OP_LDV_S))
                    for (k = 0; k < (u32)(ip->aux & 15); k++)
                        MARK(x[k]);
                break;
            case OP_LD64:
            case OP_LD32S64:
            case OP_LD16S64:
            case OP_LD8S64:
                /* (from a parameter of the launch: what the host passed, a number or an address of device memory;
                   but when the parameters are a copy in the frame, the kernel may have written to them) */
                if (SRC(ip->a) && !(ip->a < 0 && t->fx[-1 - ip->a]->kind == FX_PARAM && !t->pcopy))
                    MARK(ip->d);
                break;
            case OP_LD64_S:
            case OP_LD32S64_S:
            case OP_LD16S64_S:
            case OP_LD8S64_S:
            case OP_CVTA_SHARED:
            case OP_ATOM_S:
                MARK(ip->d);
                break;
            case OP_BRA:
            case OP_BRT:
            case OP_BRF:
            case OP_SKIPF:
            case OP_SKIPT:
            case OP_BRX:
            case OP_BADFUNC:
            case OP_TRAP:
            case OP_RET:
            case OP_EXIT:
            case OP_BAR:
            case OP_ST8:
            case OP_ST16:
            case OP_ST32:
            case OP_ST64:
            case OP_STV:
            case OP_ST8_S:
            case OP_ST16_S:
            case OP_ST32_S:
            case OP_ST64_S:
            case OP_STV_S:
            case OP_ATOM: /* (words of 32 bits only) */
            case OP_FGEN:
                break; /* no register is set, or one to what is no address */
            default: {
                /* the fields that are slots: those its pattern names (a field that is not used holds 0, which is
                   no register 0); of an instruction without a pattern, all */
                const char *q;
                int ua = 1, ub = 1, uc = 1, ue = 1, ud = 1;
                for (k = 0; simple[k].t; k++)
                    if (simple[k].op == ip->op)
                        break;
                if (simple[k].t) {
                    ua = ub = uc = ue = ud = 0;
                    for (q = simple[k].t; *q; q++)
                        if (*q == '$') {
                            q++;
                            ua |= *q == 'A' || *q == 'a';
                            ub |= *q == 'B' || *q == 'b';
                            uc |= *q == 'C' || *q == 'c';
                            ue |= *q == 'E' || *q == 'e';
                            ud |= *q == 'D';
                            if (!*q)
                                break;
                        }
                }
                if (ud && ((ua && SRC(ip->a)) || (ub && SRC(ip->b)) || (uc && SRC(ip->c)) || (ue && SRC(ip->e))))
                    MARK(ip->d);
            }
                break;
            }
        }
    }
#undef SRC
#undef MARK
}

static void go(Tr *t, s32 from, s32 to)
{
    putf(t, "{ %spc = %du; continue; }\n", to <= from ? "if (c.dead != 0u) return; " : "", to);
}

/* ---- the branches of a function as ifs and loops ----
   Metal's language has no goto, and the loop around a switch that stands in for one costs a fifth of a kernel's time
   (measured). Most functions need none: their forward branches skip what an if (with or without an else) holds,
   their backward ones close a loop, and the rest leave a loop, start its next round or return. structure() says
   for every branch which of these it is, if all of them are one and the ifs and loops lie one inside another;
   otherwise the function is written with the switch. */
enum { B_NONE, B_IF, B_ELSE, B_LOOPEND, B_BREAK, B_CONT, B_RET, B_DEAD };

typedef struct Span {
    u32 lo, hi; /* instructions lo..hi */
    int loop;
} Span;

static s64 target(McFunc *f, u32 i)
{
    Ins *ip = &f->code[i];
    switch (ip->op) {
    case OP_BRA: return (s64)i + ip->a;
    case OP_BRT:
    case OP_BRF: return (s64)i + ip->b;
    case OP_SKIPF:
    case OP_SKIPT: return (s64)i + 1 + ip->b;
    }
    return -1;
}

/* where the branch at i ends up: a branch to an unconditional jump goes where that goes (the compiler leaves such
   jumps behind a function's last block, one for an edge that it split) */
static s64 lands(McFunc *f, u32 i)
{
    s64 to = target(f, i);
    int steps = 0;
    while (to >= 0 && to < (s64)f->ncode && f->code[to].op == OP_BRA && steps++ < 16)
        to = target(f, (u32)to);
    return to;
}

/* the loop that instruction i is in, the innermost: its index in sp, or -1 */
static int loop_of(const Span *sp, int nsp, u32 i)
{
    int k, best = -1;
    for (k = 0; k < nsp; k++)
        if (sp[k].loop && sp[k].lo <= i && i <= sp[k].hi && (best < 0 || sp[k].hi - sp[k].lo < sp[best].hi - sp[best].lo))
            best = k;
    return best;
}

/* how[i]: what the branch at i is; closes[i]: the braces that close before instruction i (i up to ncode);
   opens[i]: the loops that begin there. 0 if the function is not of this shape. */
static int structure(McFunc *f, u8 *how, u16 *closes, u16 *opens)
{
    Span *sp;
    int nsp = 0, k, l, ok = 1;
    u32 i, n = f->ncode;
    const char *e = getenv("MCUDA_METAL_STRUCT");
    if (e && e[0] == '0')
        return 0;
    sp = (Span *)malloc(((u64)n * 2 + 2) * sizeof *sp);
    if (!sp)
        return 0;
    /* what no branch reaches is not written (the jumps that were skipped over, mostly) */
    {
        u8 *seen = (u8 *)calloc(n + 1, 1);
        u32 *todo = (u32 *)malloc(((u64)n + 1) * sizeof *todo), ntodo = 0;
        if (!seen || !todo) {
            free(seen);
            free(todo);
            free(sp);
            return 0;
        }
        todo[ntodo++] = 0;
        while (ntodo) {
            i = todo[--ntodo];
            while (i < n && seen[i] != 1) {
                u32 op = f->code[i].op;
                s64 to = lands(f, i);
                seen[i] = 1;
                if (op == OP_BRX || to > (s64)n) {
                    ok = 0;
                    break;
                }
                if (to >= 0 && to < (s64)n && !seen[to]) {
                    seen[to] = 2; /* (noted: so at most n are) */
                    todo[ntodo++] = (u32)to;
                }
                if (op == OP_BRA || op == OP_RET || op == OP_EXIT || op == OP_TRAP || op == OP_BADFUNC)
                    break;
                i++;
            }
            if (!ok)
                break;
        }
        for (i = 0; i < n; i++)
            if (!seen[i])
                how[i] = B_DEAD;
        free(seen);
        free(todo);
        if (!ok) {
            free(sp);
            return 0;
        }
    }
    /* the loops: from where a backward branch goes to the last branch that goes there */
    for (i = 0; i < n; i++) {
        s64 to = how[i] == B_DEAD ? -1 : lands(f, i);
        if (f->code[i].op == OP_BRX || to > (s64)n) {
            free(sp);
            return 0;
        }
        if (to >= 0 && to <= (s64)i && f->code[to].op != OP_RET) {
            for (k = 0; k < nsp; k++)
                if (sp[k].lo == (u32)to)
                    break;
            if (k == nsp)
                sp[nsp].lo = (u32)to, sp[nsp].loop = 1, nsp++;
            sp[k].hi = i;
        }
    }
    for (i = 0; i < n && ok; i++) {
        s64 to = lands(f, i);
        int lp;
        if (to < 0 || how[i])
            continue;
        lp = loop_of(sp, nsp, i);
        if (to < (s64)n && f->code[to].op == OP_RET)
            how[i] = B_RET;
        else if (to <= (s64)i) {
            if (lp >= 0 && sp[lp].lo == (u32)to)
                how[i] = sp[lp].hi == i ? B_LOOPEND : B_CONT;
            else
                ok = 0;
        } else if (to == (s64)n)
            how[i] = B_RET;
        else if (lp >= 0 && (u32)to == sp[lp].hi + 1)
            how[i] = B_BREAK;
        else {
            u32 last = (u32)to - 1; /* an else? The part skipped ends with a jump over what follows */
            s64 x = last > i ? lands(f, last) : -1;
            how[i] = B_IF;
            if (last > i && how[last] == B_ELSE)
                ok = 0; /* (two branches to one else) */
            else if (last > i && how[last] == B_NONE && f->code[last].op == OP_BRA && x > to && x < (s64)n && f->code[x].op != OP_RET &&
                     !(loop_of(sp, nsp, last) >= 0 && (u32)x == sp[loop_of(sp, nsp, last)].hi + 1)) {
                how[last] = B_ELSE;
                if (last > i + 1)
                    sp[nsp].lo = i + 1, sp[nsp].hi = last - 1, sp[nsp].loop = 0, nsp++;
                sp[nsp].lo = (u32)to, sp[nsp].hi = (u32)x - 1, sp[nsp].loop = 0, nsp++;
                closes[x]++;
            } else {
                sp[nsp].lo = i + 1, sp[nsp].hi = (u32)to - 1, sp[nsp].loop = 0, nsp++;
                closes[to]++;
            }
        }
    }
    /* one inside another, or apart; and no loop ends inside an if that it did not begin in */
    for (k = 0; k < nsp && ok; k++)
        for (l = 0; l < nsp && ok; l++) {
            const Span *a = &sp[k], *b = &sp[l];
            if (k == l || a->hi < b->lo || b->hi < a->lo)
                continue;
            if (!((a->lo <= b->lo && b->hi <= a->hi) || (b->lo <= a->lo && a->hi <= b->hi)))
                ok = 0;
            else if (a->loop && !b->loop && a->lo < b->lo && a->hi == b->hi)
                ok = 0;
            else if (a->loop && !b->loop && a->lo == b->lo && a->hi > b->hi)
                ok = 0; /* (the loop would begin inside the if and end outside) */
            else if (a->loop && b->loop && a->lo == b->lo)
                ok = 0;
        }
    for (k = 0; k < nsp && ok; k++)
        if (sp[k].loop)
            opens[sp[k].lo]++;
    free(sp);
    return ok;
}

/* the branch at i, in a function that structure() took */
static void branch(Tr *t, McFunc *f, u32 i, int how)
{
    Ins *ip = &f->code[i];
    char cond[80], not[80];
    int j, always = ip->op == OP_BRA;
    if (!always) {
        int on_true = ip->op == OP_BRT || ip->op == OP_SKIPT;
        sprintf(cond, "%.60s %s 0u", W(t, ip->a), on_true ? "!=" : "==");
        sprintf(not, "%.60s %s 0u", W(t, ip->a), on_true ? "==" : "!=");
    } else
        strcpy(cond, "true"), strcpy(not, "false");
    switch (how) {
    case B_IF:
        putf(t, "        if (%s) {\n", not);
        break;
    case B_ELSE:
        put(t, "        } else {\n");
        break;
    case B_LOOPEND:
        if (always)
            put(t, "        if (c.dead != 0u) return;\n        }\n");
        else
            putf(t, "        if (c.dead != 0u) return;\n        if (%s) continue;\n        break;\n        }\n", cond);
        break;
    case B_BREAK:
        putf(t, "        if (%s) break;\n", cond);
        break;
    case B_CONT:
        putf(t, "        if (%s) { if (c.dead != 0u) return; continue; }\n", cond);
        break;
    case B_RET:
        putf(t, "        if (%s) {\n", cond);
        for (j = 0; j < f->nrets; j++)
            if (f->rets[j].isreg)
                putf(t, "        q%d_ = %s;\n", j, U(t, f->rets[j].slot));
        put(t, "        return;\n        }\n");
        break;
    }
}

static void function(Tr *t, int index)
{
    Fn *fn = &t->fn[index];
    McFunc *f = fn->f;
    u8 *lead, *how = 0;
    u16 *closes = 0, *opens = 0;
    u32 i, k;
    int j, flat = 0;
    t->cur = fn;
    t->fx = (Fix **)calloc(f->nconst + 1, sizeof(Fix *));
    lead = (u8 *)calloc(f->ncode + 2, 1);
    t->wide = (u8 *)calloc(f->nreg + 1, 1);
    if (!t->fx || !lead || !t->wide) {
        fail(t, "out of memory%s", 0, 0);
        goto done;
    }
    for (i = 0; i < f->nfix; i++) {
        s32 s = f->fix[i].slot;
        if (s >= 0 || (u32)(-1 - s) >= f->nconst) {
            fail(t, "internal error: a per-thread value in a register%s", 0, 0);
            goto done;
        }
        t->fx[-1 - s] = &f->fix[i];
    }
    kinds(t, f, index == t->nfn - 1);
    /* where branches go */
    for (i = 0; i < f->ncode; i++) {
        Ins *ip = &f->code[i];
        s64 to = -1;
        switch (ip->op) {
        case OP_BRA:
            to = (s64)i + ip->a;
            break;
        case OP_BRT:
        case OP_BRF:
            to = (s64)i + ip->b;
            break;
        case OP_SKIPF:
        case OP_SKIPT:
            to = (s64)i + 1 + ip->b;
            break;
        case OP_BRX: {
            s32 *x = f->xtra + ip->e;
            for (j = 0; j < x[0]; j++)
                if ((u32)x[1 + j] <= f->ncode)
                    lead[x[1 + j]] = 1;
            break;
        }
        }
        if (to >= 0) {
            if (to > (s64)f->ncode) {
                fail(t, "internal error: a branch out of %s", f->name, 0);
                goto done;
            }
            lead[to] = 1;
        }
    }
    putf(t, "/* %s */\nstatic void f%d(thread MC &c, uint sp", f->name, index);
    for (j = 0; j < f->nparams; j++)
        if (f->params[j].isreg)
            putf(t, ", ulong a%d_", j);
    for (j = 0; j < f->nrets; j++)
        if (f->rets[j].isreg)
            putf(t, ", thread ulong &q%d_", j);
    how = (u8 *)calloc(f->ncode + 2, 1);
    closes = (u16 *)calloc(f->ncode + 2, sizeof *closes);
    opens = (u16 *)calloc(f->ncode + 2, sizeof *opens);
    flat = how && closes && opens && structure(f, how, closes, opens);
    put(t, flat ? ")\n{\n" : ")\n{\n    uint pc = 0u;\n");
    for (i = 0; i < f->nreg; i++)
        putf(t, "%sr%u = 0ul%s", i % 12 ? ", " : "    ulong ", i, i % 12 == 11 || i + 1 == f->nreg ? ";\n" : "");
    for (j = 0; j < f->nparams; j++)
        if (f->params[j].isreg)
            putf(t, "    %s = a%d_;\n", D(t, f->params[j].slot), j);
    if (!flat)
        put(t, "    for (;;) {\n        switch (pc) {\n        case 0u:\n");
    for (i = 0; i < f->ncode && !t->failed; i++) {
        Ins *ip = &f->code[i];
        if (flat) {
            for (k = 0; k < closes[i]; k++)
                put(t, "        }\n");
            for (k = 0; k < opens[i]; k++)
                put(t, "        for (;;) {\n");
            if (how[i] == B_DEAD)
                continue;
            if (how[i]) {
                branch(t, f, i, how[i]);
                continue;
            }
        } else if (lead[i] && i)
            putf(t, "        case %uu:\n", i);
        for (k = 0; simple[k].t; k++)
            if (simple[k].op == ip->op)
                break;
        if (simple[k].t) {
            tm(t, ip, simple[k].t);
            continue;
        }
        if (ip->op >= OP_SETP_U32 && ip->op < OP_SETP_F32) {
            static const char *const rel[6] = {"==", "!=", "<", "<=", ">", ">="};
            static const char *const cast[4] = {"", "(int)", "", "(long)"};
            int g = (ip->op - OP_SETP_U32) / 6, r = (ip->op - OP_SETP_U32) % 6;
            if (g < 2)
                putf(t, "        %s = (ulong)(%s%s %s %s%s);\n", D(t, ip->d), cast[g], W(t, ip->a), rel[r], cast[g], W(t, ip->b));
            else
                putf(t, "        %s = (ulong)(%s%s %s %s%s);\n", D(t, ip->d), cast[g], U(t, ip->a), rel[r], cast[g], U(t, ip->b));
            continue;
        }
        if (ip->op >= OP_SETP_F32 && ip->op < OP_SETP_F64) {
            putf(t, "        %s = (ulong)mc_fcmp(%uu, %s, %s);\n", D(t, ip->d), (unsigned)(ip->op - OP_SETP_F32), W(t, ip->a), W(t, ip->b));
            continue;
        }
        if (ip->op >= OP_LD8 && ip->op <= OP_LD64) {
            load(t, ip, ip->op - OP_LD8, 0);
            continue;
        }
        if (ip->op >= OP_LD8_S && ip->op <= OP_LD64_S) {
            load(t, ip, ip->op - OP_LD8_S, 1);
            continue;
        }
        switch (ip->op) {
        case OP_BRA:
            put(t, "        ");
            go(t, (s32)i, (s32)i + ip->a);
            break;
        case OP_BRT:
            putf(t, "        if (%s != 0u) ", W(t, ip->a));
            go(t, (s32)i, (s32)i + ip->b);
            break;
        case OP_BRF:
            putf(t, "        if (%s == 0u) ", W(t, ip->a));
            go(t, (s32)i, (s32)i + ip->b);
            break;
        case OP_SKIPF:
            putf(t, "        if (%s == 0u) ", W(t, ip->a));
            go(t, (s32)i, (s32)i + 1 + ip->b);
            break;
        case OP_SKIPT:
            putf(t, "        if (%s != 0u) ", W(t, ip->a));
            go(t, (s32)i, (s32)i + 1 + ip->b);
            break;
        case OP_BRX: {
            s32 *x = f->xtra + ip->e;
            putf(t, "        if (c.dead != 0u) return;\n        switch (%s) {\n", W(t, ip->a));
            for (j = 0; j < x[0]; j++)
                putf(t, "        case %du: pc = %du; break;\n", j, x[1 + j]);
            put(t, "        default: mc_fault(c, 3u); return;\n        }\n        continue;\n");
            break;
        }
        case OP_CALL:
            call(t, ip);
            break;
        case OP_CALLB:
            callb(t, ip);
            break;
        case OP_BADFUNC:
        case OP_TRAP:
            put(t, "        mc_fault(c, 2u);\n        return;\n");
            break;
        case OP_RET:
            for (j = 0; j < f->nrets; j++)
                if (f->rets[j].isreg)
                    putf(t, "        q%d_ = %s;\n", j, U(t, f->rets[j].slot));
            put(t, "        return;\n");
            break;
        case OP_EXIT:
            put(t, "        c.dead = 1u;\n        return;\n");
            break;
        case OP_BAR:
            if (ip->aux != 0 || ip->b != NOSLOT) {
                fail(t, "a barrier other than the plain bar.sync of a whole block is not translated%s", 0, 0);
                break;
            }
            put(t, "        threadgroup_barrier(mem_flags::mem_threadgroup | mem_flags::mem_device);\n");
            break;
        case OP_ST8:
        case OP_ST8_S:
            store(t, ip, 1, ip->op == OP_ST8_S);
            break;
        case OP_ST16:
        case OP_ST16_S:
            store(t, ip, 2, ip->op == OP_ST16_S);
            break;
        case OP_ST32:
        case OP_ST32_S:
            store(t, ip, 4, ip->op == OP_ST32_S);
            break;
        case OP_ST64:
        case OP_ST64_S:
            store(t, ip, 8, ip->op == OP_ST64_S);
            break;
        case OP_LDV:
        case OP_LDV_S: {
            u32 vn = ip->aux & 15, kind = ip->aux >> 4;
            s32 *xs = f->xtra + ip->e;
            if (kind > 8) {
                fail(t, "internal error: a vector load%s", 0, 0);
                break;
            }
            putf(t, "        { ulong ea_ = %s;\n", addr(t, ip->a, ip->c, ip->op == OP_LDV_S));
            for (k = 0; k < vn; k++)
                putf(t, "        ulong v%u_ = %smc_ld%s%d(c, ea_ + %uul);\n", k, ld_wrap[kind], dev(t, ip->a, ip->op == OP_LDV_S), ld_size[kind],
                     k * (u32)ld_size[kind]);
            for (k = 0; k < vn; k++)
                putf(t, "        %s = v%u_;\n", D(t, xs[k]), k);
            put(t, "        }\n");
            break;
        }
        case OP_STV:
        case OP_STV_S: {
            static const char *const ty[4] = {"uchar", "ushort", "uint", "ulong"};
            u32 vn = ip->aux & 15, kind = ip->aux >> 4;
            s32 *xs = f->xtra + ip->e;
            if (kind > 3)
                kind = 3;
            putf(t, "        { ulong ea_ = %s;\n", addr(t, ip->a, ip->c, ip->op == OP_STV_S));
            for (k = 0; k < vn; k++)
                putf(t, "        mc_st%s%u(c, ea_ + %uul, (%s)%s);\n", dev(t, ip->a, ip->op == OP_STV_S), 1U << kind, k << kind, ty[kind], U(t, xs[k]));
            put(t, "        }\n");
            break;
        }
        case OP_ATOM:
        case OP_ATOM_S: {
            u32 op = ip->aux & 15, ty = (u32)ip->aux >> 4;
            if (mc_tbits((int)ty) != 32 || ty == T_TF32) {
                fail(t, "atom and red are translated for words of 32 bits only%s", 0, 0);
                break;
            }
            putf(t, "        %s = mc_atom%s(c, %s, %uu, %uu, %s, %s);\n", D(t, ip->d), dev(t, ip->a, ip->op == OP_ATOM_S), addr(t, ip->a, ip->c, ip->op == OP_ATOM_S), op,
                 ty == T_F32 ? 2U : ty == T_S32 ? 1U : 0U, W(t, ip->b), op == AT_CAS ? W(t, ip->e) : "0u");
            break;
        }
        case OP_ISSPACEP:
            if (ip->aux == SP_SHARED)
                tm(t, ip, "$D = (ulong)(($A >> 60) == 2ul || $A < (ulong)c.shsz);");
            else if (ip->aux == SP_LOCAL)
                tm(t, ip, "$D = (ulong)(($A >> 60) == 1ul);");
            else if (ip->aux == SP_GLOBAL)
                tm(t, ip, "$D = (ulong)(($A >> 60) != 2ul && ($A >> 60) != 1ul && $A >= (ulong)c.shsz);");
            else
                tm(t, ip, "$D = 0ul;");
            break;
        case OP_TESTP:
            if (ip->aux & 16)
                fail(t, "double precision (testp) is not in the Metal Shading Language%s", 0, 0);
            else
                tm(t, ip, "$D = (ulong)mc_testp($X, $a);");
            break;
        case OP_FGEN: {
            u32 fl = (u32)ip->e, ty = fl >> FF_TYPE_SHIFT & 0xff, sub = ip->aux & 0xff;
            static const char *const pat[FG_RINT + 1] = {
                "F($A) + F($B)", "F($A) - F($B)", "F($A) * F($B)", "F($A) / F($B)", "fma(F($A), F($B), F($C))",
                0, 0, "F($a & 0x7fffffffu)", "F($a ^ 0x80000000u)", "1.0f / F($A)", "sqrt(F($A))", "rsqrt(F($A))", "sin(F($A))",
                "cos(F($A))", "log2(F($A))", "exp2(F($A))", "tanh(F($A))", "F(($b & 0x7fffffffu) | ($a & 0x80000000u))", 0};
            char b[200];
            if (ty != T_F32) {
                fail(t, ty == T_F64 ? "double precision is not in the Metal Shading Language%s" : "arithmetic on halves is not translated%s", 0, 0);
                break;
            }
            if ((fl & FF_RMODE) != MC_RN || sub > FG_RINT || (fl & (FF_NAN | FF_ABS | FF_XORSIGN | FF_3SRC))) {
                fail(t, "a floating-point instruction with a rounding mode or a rare modifier is not translated%s (flags 0x%lx)", 0, fl);
                break;
            }
            if (sub == FG_MIN || sub == FG_MAX)
                sprintf(b, "$D = (ulong)mc_fminmax($a, $b, %uu);", sub == FG_MAX);
            else if (!pat[sub]) {
                fail(t, "a floating-point instruction that is not translated%s (%lu)", 0, sub);
                break;
            } else
                sprintf(b, fl & FF_SAT ? "$D = FB(mc_sat01(%s));" : "$D = FB(%s);", pat[sub]);
            tm(t, ip, b);
            break;
        }
        case OP_CVT:
            cvt(t, ip);
            break;
        default:
            if ((ip->op >= OP_SETP_F64 && ip->op < OP_SETP_END) || (ip->op >= OP_FADD64 && ip->op <= OP_FSQRT64) ||
                ip->op == OP_CVT_F64_S32 || ip->op == OP_CVT_F64_U32 || ip->op == OP_CVT_F64_S64 || ip->op == OP_CVT_F64_U64 ||
                ip->op == OP_CVT_S32_F64Z || ip->op == OP_CVT_S64_F64Z || ip->op == OP_CVT_F64_F32 || ip->op == OP_CVT_F32_F64)
                fail(t, "double precision is not in the Metal Shading Language%s", 0, 0);
            else if (ip->op == OP_WSYNC)
                fail(t, "the warp-synchronous instructions (shuffles, votes, mma) are not translated%s", 0, 0);
            else if (ip->op == OP_CALLI)
                fail(t, "a call through a pointer is not translated%s", 0, 0);
            else
                fail(t, "an instruction that is not translated%s (internal number %lu)", 0, ip->op);
            break;
        }
    }
    if (flat) {
        for (k = 0; k < closes[f->ncode]; k++)
            put(t, "        }\n");
        put(t, "}\n\n");
    } else
        put(t, "        default:\n            return;\n        }\n        return;\n    }\n}\n\n");
done:
    free(t->fx);
    free(lead);
    free(how);
    free(closes);
    free(opens);
    free(t->wide);
    t->fx = 0;
    t->wide = 0;
}

/* f and what it calls, each once, a function after the ones it calls; the index of f, or -1. path: the functions
   on the way down to this one. */
static int visit(Tr *t, McFunc *f, McFunc **path, int npath)
{
    u32 i, need = 0;
    int k = fn_index(t, f);
    if (k >= 0)
        return k;
    for (k = 0; k < npath; k++)
        if (path[k] == f) {
            fail(t, "%s calls itself, which the Metal Shading Language does not allow", f->name, 0);
            return -1;
        }
    if (npath == 64) {
        fail(t, "calls nested too deeply at %s", f->name, 0);
        return -1;
    }
    if (!f->has_body || (!f->decoded && mc_func_decode(f) < 0)) {
        fail(t, "%s cannot be decoded", f->name, 0);
        return -1;
    }
    /* A variable of the module that lies outside the arena (one bound to a host object, as every variable at file scope of a
       .cu file is) cannot be reached there: the kernel works on a copy in the arena, which metal.c brings up to date before
       each launch and copies back after it. */
    {
        Gvar *g;
        u32 j;
        int k;
        for (g = f->mod->gvars; g; g = g->next) {
            if (g->space == SP_SHARED || !g->addr || mc_metal_inarena(g->addr))
                continue;
            for (k = 0; k < t->ngv; k++)
                if (t->gv[k] == g)
                    break;
            if (k < t->ngv)
                continue;
            for (j = 0; j < f->nconst; j++)
                if (f->ctemplate[j].u - (u64)g->addr < (g->size ? g->size : 1)) {
                    u8 *sh = mc_metal_shadow(g->addr, g->size);
                    Gvar **gv = (Gvar **)realloc(t->gv, (size_t)(t->ngv + 1) * sizeof *gv);
                    u8 **gs = (u8 **)realloc(t->gsh, (size_t)(t->ngv + 1) * sizeof *gs);
                    if (gv)
                        t->gv = gv;
                    if (gs)
                        t->gsh = gs;
                    if (!sh || !gv || !gs) {
                        fail(t, "the variable %s is in host memory, and the arena has no room for a copy of it", g->name, 0);
                        return -1;
                    }
                    t->gv[t->ngv] = g;
                    t->gsh[t->ngv++] = sh;
                    break;
                }
        }
    }
    path[npath] = f;
    for (i = 0; i < f->ncode; i++) {
        Ins *ip = &f->code[i];
        McFunc *g;
        if (ip->op == OP_ALLOCA || ip->op == OP_STACKSAVE || ip->op == OP_STACKRESTORE) {
            fail(t, "alloca (in %s) is not translated", f->name, 0);
            return -1;
        }
        if (ip->op != OP_CALL)
            continue;
        g = callee(f, ip);
        if (g && g->alias)
            g = g->alias;
        if (!g) {
            fail(t, "internal error: a call of nothing in %s", f->name, 0);
            return -1;
        }
        k = visit(t, g, path, npath + 1);
        if (k < 0)
            return -1;
        if (t->fn[k].need > need)
            need = t->fn[k].need;
    }
    if (t->nfn == t->capfn) {
        Fn *q;
        t->capfn = t->capfn ? t->capfn * 2 : 16;
        q = (Fn *)realloc(t->fn, (size_t)t->capfn * sizeof(Fn));
        if (!q) {
            fail(t, "out of memory%s", 0, 0);
            return -1;
        }
        t->fn = q;
    }
    t->fn[t->nfn].f = f;
    t->fn[t->nfn].need = A16(f->mem_bytes) + need;
    return t->nfn++;
}

/* 1 if the address of a parameter of kernel f is used for something else than the address of a load: then the
   parameters are copied into the thread's own memory, where they can be written and pointed to. (A field that is no
   slot may look like one here: the copy is then made without need.) */
static int param_escapes(McFunc *f)
{
    u32 i, j;
    for (j = 0; j < f->nfix; j++) {
        s32 s = f->fix[j].slot;
        if (f->fix[j].kind != FX_PARAM)
            continue;
        for (i = 0; i < f->ncode; i++) {
            Ins *ip = &f->code[i];
            int ld = ip->op >= OP_LD8 && ip->op <= OP_LD64;
            if ((ip->a == s && !ld) || ip->b == s || (ip->c == s && !ld) || ip->d == s || ip->e == s)
                return 1;
        }
        for (i = 0; i < f->nxtra; i++)
            if (f->xtra[i] == s)
                return 1;
    }
    return 0;
}

/* What every kernel's source begins with. The functions on bits are the interpreter's (ptxexec.c), in this language. */
static const char *const prelude[] = {
    "#include <metal_stdlib>",
    "using namespace metal;",
    "#define LT 0x1000000000000000ul",
    "#define ST 0x2000000000000000ul",
    "#define PT 0x3000000000000000ul",
    "#define F(x) as_type<float>((uint)(x))",
    "#define FB(f) ((ulong)as_type<uint>((float)(f)))",
    "#define NANW(w) (((w) & 0x7fffffffu) > 0x7f800000u)",
    "typedef uint u32; typedef ulong u64; typedef int s32; typedef long s64; typedef char s8; typedef short s16;",
    "struct MU { ulong base, len; uint grid[3]; uint block[3]; uint dynsh, totsh; };",
    "struct MC { device uchar *H; constant uchar *P; thread uchar *L; threadgroup uchar *S; device atomic_uint *E;",
    "  ulong base, len; uint shsz, cf, dead, lin, dynsh, totsh; uint3 tid, cta, ntid, ncta; };",
    "static void mc_fault(thread MC &c, uint k) { atomic_store_explicit(c.E, k, memory_order_relaxed); c.dead = 1u; }",
    "#define MC_LD(N, T) static T mc_ld##N(thread MC &c, ulong a) { uint t = (uint)(a >> 60); "
    "if (t == 0u) { ulong o = a - c.base; if (BAD(o, sizeof(T))) { mc_fault(c, 1u); return 0; } return *(device A_##T *)(c.H + o); } "
    "if (t == 1u) return *(thread A_##T *)(c.L + (uint)a); if (t == 2u) return *(threadgroup A_##T *)(c.S + (uint)a); "
    "return *(constant A_##T *)(c.P + (uint)a); }",
    "#define MC_ST(N, T) static void mc_st##N(thread MC &c, ulong a, T v) { uint t = (uint)(a >> 60); "
    "if (t == 0u) { ulong o = a - c.base; if (BAD(o, sizeof(T))) { mc_fault(c, 1u); return; } *(device A_##T *)(c.H + o) = v; } "
    "else if (t == 1u) *(thread A_##T *)(c.L + (uint)a) = v; else if (t == 2u) *(threadgroup A_##T *)(c.S + (uint)a) = v; "
    "else mc_fault(c, 1u); }",
    "#define MC_LDD(N, T) static T mc_ldd##N(thread MC &c, ulong a) { ulong o = a - c.base; "
    "if (BAD(o, sizeof(T))) { mc_fault(c, 1u); return 0; } return *(device A_##T *)(c.H + o); }",
    "#define MC_STD(N, T) static void mc_std##N(thread MC &c, ulong a, T v) { ulong o = a - c.base; "
    "if (BAD(o, sizeof(T))) { mc_fault(c, 1u); return; } *(device A_##T *)(c.H + o) = v; }",
    "MC_LD(1, uchar) MC_LD(2, ushort) MC_LD(4, uint) MC_LD(8, ulong)",
    "MC_ST(1, uchar) MC_ST(2, ushort) MC_ST(4, uint) MC_ST(8, ulong)",
    "MC_LDD(1, uchar) MC_LDD(2, ushort) MC_LDD(4, uint) MC_LDD(8, ulong)",
    "MC_STD(1, uchar) MC_STD(2, ushort) MC_STD(4, uint) MC_STD(8, ulong)",
    "static ulong mc_sea(thread MC &c, ulong a) { return a < (ulong)c.shsz ? a | ST : (a - 0x100000000ul) < (ulong)c.shsz ? (a - 0x100000000ul) | ST : a; }",
    "static ulong mc_ldn(thread MC &c, ulong a, uint n) { ulong v = 0ul; for (uint i = 0u; i < n; i++) v |= (ulong)mc_ld1(c, a + i) << (8u * i); return v; }",
    "static void mc_stn(thread MC &c, ulong a, ulong v, uint n) { for (uint i = 0u; i < n; i++) mc_st1(c, a + i, (uchar)(v >> (8u * i))); }",
    "static ulong mc_cpy(thread MC &c, ulong d, ulong s, ulong n) { for (ulong i = 0ul; i < n && c.dead == 0u; i++) mc_st1(c, d + i, mc_ld1(c, s + i)); return d; }",
    "static ulong mc_mov(thread MC &c, ulong d, ulong s, ulong n) { if (d <= s) return mc_cpy(c, d, s, n); "
    "for (ulong i = n; i > 0ul && c.dead == 0u; i--) mc_st1(c, d + i - 1ul, mc_ld1(c, s + i - 1ul)); return d; }",
    "static ulong mc_set(thread MC &c, ulong d, uint v, ulong n) { for (ulong i = 0ul; i < n && c.dead == 0u; i++) mc_st1(c, d + i, (uchar)v); return d; }",
    "static uint mc_atnv(uint op, uint ty, uint old, uint x, uint y) { switch (op) { case 0u: return old & x; case 1u: return old | x; "
    "case 2u: return old ^ x; case 3u: return old == x ? y : old; case 4u: return x; "
    "case 5u: return ty == 2u ? as_type<uint>(F(old) + F(x)) : old + x; case 6u: return old >= x ? 0u : old + 1u; "
    "case 7u: return (old == 0u || old > x) ? x : old - 1u; default: break; } "
    "bool less = ty == 2u ? F(x) < F(old) : ty == 1u ? (int)x < (int)old : x < old; "
    "bool more = ty == 2u ? F(x) > F(old) : ty == 1u ? (int)x > (int)old : x > old; "
    "return op == 8u ? (less ? x : old) : (more ? x : old); }",
    "#define MC_CAS(AS, PTR) { AS atomic_uint *p = (AS atomic_uint *)(PTR); uint old, e; "
    "do { old = atomic_load_explicit(p, memory_order_relaxed); e = old; } "
    "while (!atomic_compare_exchange_weak_explicit(p, &e, mc_atnv(op, ty, old, x, y), memory_order_relaxed, memory_order_relaxed)); return (ulong)old; }",
    "static ulong mc_atom(thread MC &c, ulong a, uint op, uint ty, uint x, uint y) { uint t = (uint)(a >> 60); "
    "if (t == 0u) { ulong o = a - c.base; if (BAD(o, 4ul)) { mc_fault(c, 1u); return 0ul; } MC_CAS(device, c.H + o) } "
    "if (t == 2u) MC_CAS(threadgroup, c.S + (uint)a) "
    "if (t == 1u) { thread uint *q = (thread uint *)(c.L + (uint)a); uint old = *q; *q = mc_atnv(op, ty, old, x, y); return (ulong)old; } "
    "mc_fault(c, 1u); return 0ul; }",
    "static ulong mc_atomd(thread MC &c, ulong a, uint op, uint ty, uint x, uint y) { ulong o = a - c.base; "
    "if (BAD(o, 4ul)) { mc_fault(c, 1u); return 0ul; } MC_CAS(device, c.H + o) }",
    "static u32 mc_clz32(u32 x) { return x == 0u ? 32u : (u32)clz(x); }",
    "static u32 mc_clz64(u64 x) { return (x >> 32) != 0ul ? mc_clz32((u32)(x >> 32)) : 32u + mc_clz32((u32)x); }",
    "static u32 mc_bfind32(u32 v, u32 sg, u32 aux) { if (sg != 0u && (v & 0x80000000u) != 0u) v = ~v; u32 r = v != 0u ? 31u - mc_clz32(v) : 0xffffffffu; "
    "if (aux != 0u && v != 0u) r = 31u - r; return r; }",
    "static u32 mc_bfind64(u64 v, u32 sg, u32 aux) { if (sg != 0u && (v >> 63) != 0ul) v = ~v; u32 r = v != 0ul ? 63u - mc_clz64(v) : 0xffffffffu; "
    "if (aux != 0u && v != 0ul) r = 63u - r; return r; }",
    "static u64 mc_umulh(u64 a, u64 b) { u64 al = a & 0xfffffffful, ah = a >> 32, bl = b & 0xfffffffful, bh = b >> 32; "
    "u64 ll = al * bl, lh = al * bh, hl = ah * bl, hh = ah * bh; u64 mid = (ll >> 32) + (lh & 0xfffffffful) + (hl & 0xfffffffful); "
    "return hh + (lh >> 32) + (hl >> 32) + (mid >> 32); }",
    "static u64 mc_smulh(u64 a, u64 b) { u64 r = mc_umulh(a, b); if ((s64)a < 0l) r -= b; if ((s64)b < 0l) r -= a; return r; }",
    "static u32 mc_mul24(u32 a, u32 b, u32 sg, u32 hi) { s64 p, q; if (sg != 0u) { p = (s64)((s32)(a << 8) >> 8); q = (s64)((s32)(b << 8) >> 8); } "
    "else { p = (s64)(a & 0xffffffu); q = (s64)(b & 0xffffffu); } p *= q; return hi != 0u ? (u32)((u64)p >> 16) : (u32)p; }",
    "static u32 mc_shf(u32 a, u32 b, u32 c, u32 clamp, u32 right) { u32 s = clamp != 0u ? (c > 32u ? 32u : c) : c & 31u; "
    "if (right != 0u) return s == 0u ? a : s == 32u ? b : (b << (32u - s) | a >> s); return s == 0u ? b : s == 32u ? a : (b << s | a >> (32u - s)); }",
    "static u64 mc_bfe(u64 a, u32 pos, u32 len, u32 msb, u32 sgn) { u64 d = 0ul, sbit = 0ul; pos &= 0xffu; len &= 0xffu; "
    "if (sgn != 0u && len != 0u) { u32 sp = pos + len - 1u < msb ? pos + len - 1u : msb; sbit = a >> sp & 1ul; } "
    "for (u32 i = 0u; i <= msb; i++) { u64 bit = (i < len && pos + i <= msb) ? a >> (pos + i) & 1ul : sbit; d |= bit << i; } return d; }",
    "static u64 mc_bfi(u64 a, u64 b, u32 pos, u32 len, u32 msb) { pos &= 0xffu; len &= 0xffu; "
    "for (u32 i = 0u; i < len && pos + i <= msb; i++) b = (b & ~(1ul << (pos + i))) | (a >> i & 1ul) << (pos + i); return b; }",
    "static u32 mc_prmt(u32 a, u32 b, u32 c, u32 mode) { u64 src = (u64)b << 32 | (u64)a; u32 r = 0u, s = c & 3u, idx; "
    "for (u32 k = 0u; k < 4u; k++) { if (mode == 0u) { idx = c >> (4u * k) & 15u; u32 byte = (u32)(src >> (8u * (idx & 7u))) & 0xffu; "
    "if ((idx & 8u) != 0u) byte = (byte & 0x80u) != 0u ? 0xffu : 0u; r |= byte << (8u * k); continue; } "
    "idx = mode == 1u ? s + k : mode == 2u ? (s - k) & 7u : mode == 3u ? s : mode == 4u ? (k > s ? k : s) : mode == 5u ? (k < s ? k : s) : (k & 1u) + 2u * (s & 1u); "
    "r |= ((u32)(src >> (8u * idx)) & 0xffu) << (8u * k); } return r; }",
    "static u32 mc_fns(u32 mask, u32 base, s32 offset) { s32 pos = (s32)base, inc = offset > 0 ? 1 : -1; if (base > 31u) return 0xffffffffu; "
    "if (offset == 0) return (mask >> base & 1u) != 0u ? base : 0xffffffffu; u32 count = (u32)(offset > 0 ? offset : -offset) - 1u; "
    "for (; pos >= 0 && pos < 32; pos += inc) if ((mask >> (u32)pos & 1u) != 0u) { if (count == 0u) return (u32)pos; count--; } return 0xffffffffu; }",
    "static u32 mc_szext(u32 a, u32 b, u32 clamp, u32 sgn) { u32 b1 = b & 31u; bool too = b >= 32u && clamp != 0u; u32 mask = too ? 0u : 0xffffffffu << b1, sp = (b1 - 1u) & 31u; "
    "u32 sb = (b1 == 0u || too || sgn == 0u) ? 0u : a >> sp & 1u; return (a & ~mask) | (sb != 0u ? mask : 0u); }",
    "static u32 mc_bmsk(u32 a, u32 b, u32 clamp) { u32 a1 = a & 31u, mask0 = 0xffffffffu << a1, b1 = b & 31u, sum = a1 + b1, mask1 = sum >= 32u ? 0u : 0xffffffffu << sum; "
    "bool so = sum >= 32u, po = false, wo = false; if (clamp != 0u) { if (a >= 32u) { po = true; mask0 = 0u; } if (b >= 32u) wo = true; } "
    "if (so || po || wo) mask1 = 0u; else if (b1 == 0u) mask1 = 0xffffffffu; return mask0 & ~mask1; }",
    "static u32 mc_lop3(u32 a, u32 b, u32 c, u32 lut) { u32 r = 0u; for (u32 i = 0u; i < 8u; i++) if ((lut >> i & 1u) != 0u) "
    "r |= ((i & 4u) != 0u ? a : ~a) & ((i & 2u) != 0u ? b : ~b) & ((i & 1u) != 0u ? c : ~c); return r; }",
    "static u32 mc_dp4a(u32 a, u32 b, u32 c, u32 aux) { for (u32 i = 0u; i < 4u; i++) { "
    "s32 x = (aux & 1u) != 0u ? (s32)(s8)(a >> (8u * i)) : (s32)(a >> (8u * i) & 0xffu); "
    "s32 y = (aux & 2u) != 0u ? (s32)(s8)(b >> (8u * i)) : (s32)(b >> (8u * i) & 0xffu); c += (u32)(x * y); } return c; }",
    "static u32 mc_dp2a(u32 a, u32 b, u32 c, u32 aux) { u32 sel = (aux & 4u) != 0u ? 2u : 0u; for (u32 i = 0u; i < 2u; i++) { "
    "s32 x = (aux & 1u) != 0u ? (s32)(s16)(a >> (16u * i)) : (s32)(a >> (16u * i) & 0xffffu); "
    "s32 y = (aux & 2u) != 0u ? (s32)(s8)(b >> (8u * (sel + i))) : (s32)(b >> (8u * (sel + i)) & 0xffu); c += (u32)(x * y); } return c; }",
    "static u32 mc_f2s32(float f) { if (NANW(as_type<uint>(f))) return 0u; if (f >= 2147483648.0f) return 0x7fffffffu; "
    "if (f <= -2147483648.0f) return 0x80000000u; return (u32)(s32)f; }",
    "static u32 mc_f2u32(float f) { if (NANW(as_type<uint>(f)) || f <= 0.0f) return 0u; if (f >= 4294967296.0f) return 0xffffffffu; return (u32)f; }",
    "static u64 mc_f2s64(float f) { if (NANW(as_type<uint>(f))) return 0x8000000000000000ul; if (f >= 9223372036854775808.0f) return 0x7ffffffffffffffful; "
    "if (f <= -9223372036854775808.0f) return 0x8000000000000000ul; return (u64)(s64)f; }",
    "static u32 mc_fminmax(u32 a, u32 b, u32 mx) { float p = F(a), q = F(b); if (NANW(a)) return NANW(b) ? 0x7fffffffu : b; if (NANW(b)) return a; "
    "if (mx != 0u) return p > q ? a : q > p ? b : a & b; return p < q ? a : q < p ? b : a | b; }",
    /* erf: its series below 1 (twelve terms: the next is under 2^-29), and above 1 less the erfc of Abramowitz and
       Stegun 7.1.26, which is within 1.5e-7 of a value that is over 0.84 */
    "static float mc_erf(float x) { float a = fabs(x), r; if (isnan(x)) return x; if (a < 1.0f) { float z = a * a; "
    "{ float c11 = -1.0f / 918086400.0f, c10 = 1.0f / 76204800.0f, c9 = -1.0f / 6894720.0f, c8 = 1.0f / 685440.0f, "
    "c7 = -1.0f / 75600.0f, c6 = 1.0f / 9360.0f, c5 = -1.0f / 1320.0f, c4 = 1.0f / 216.0f, c3 = -1.0f / 42.0f, c2 = 0.1f, "
    "c1 = -1.0f / 3.0f; r = c11; r = r * z + c10; r = r * z + c9; r = r * z + c8; r = r * z + c7; r = r * z + c6; r = r * z + c5; "
    "r = r * z + c4; r = r * z + c3; r = r * z + c2; r = r * z + c1; r = r * z + 1.0f; } r = 1.1283791671f * a * r; } "
    "else if (a >= 4.0f) r = 1.0f; else { float t = 1.0f / (1.0f + 0.3275911f * a); "
    "r = 1.0f - ((((1.061405429f * t - 1.453152027f) * t + 1.421413741f) * t - 0.284496736f) * t + 0.254829592f) * t * exp(-a * a); } "
    "return x < 0.0f ? -r : r; }",
    "static float mc_expm1(float x) { float u = exp(x); if (u == 1.0f) return x; if (u - 1.0f == -1.0f) return -1.0f; "
    "if (isinf(u) || isnan(u)) return u; return (u - 1.0f) * (x / log(u)); }",
    "static float mc_log1p(float x) { float u = 1.0f + x; if (u == 1.0f) return x; if (isinf(u) || isnan(u) || u <= 0.0f) return log(u); "
    "return log(u) * (x / (u - 1.0f)); }",
    "static float mc_cbrt(float x) { float a = fabs(x), y; if (a == 0.0f || isinf(a) || isnan(x)) return x; y = pow(a, 1.0f / 3.0f); "
    "y = y - (y * y * y - a) / (3.0f * y * y); return x < 0.0f ? -y : y; }",
    "static float mc_hypot(float x, float y) { float a = fabs(x), b = fabs(y), t; if (isinf(a) || isinf(b)) return INFINITY; "
    "if (a < b) { t = a; a = b; b = t; } if (a == 0.0f || isnan(a) || isnan(b)) return a + b; t = b / a; return a * sqrt(1.0f + t * t); }",
    "static float mc_fdim(float x, float y) { if (isnan(x) || isnan(y)) return x + y; return x > y ? x - y : 0.0f; }",
    "static u32 mc_fcmp(u32 k, u32 wa, u32 wb) { float a = F(wa), b = F(wb); bool un = NANW(wa) || NANW(wb); switch (k) { "
    "case 0u: return !un && a == b; case 1u: return !un && (a < b || a > b); case 2u: return !un && a < b; case 3u: return !un && a <= b; "
    "case 4u: return !un && a > b; case 5u: return !un && a >= b; case 6u: return un || a == b; case 7u: return un || a != b; "
    "case 8u: return un || a < b; case 9u: return un || a <= b; case 10u: return un || a > b; case 11u: return un || a >= b; "
    "case 12u: return !un; default: return un; } }",
    "static u32 mc_testp(u32 aux, u32 w) { u32 e = w >> 23 & 0xffu, m = w & 0x7fffffu; switch (aux & 15u) { case 0u: return e != 255u; "
    "case 1u: return e == 255u && m == 0u; case 2u: return !(e == 255u && m != 0u); case 3u: return e == 255u && m != 0u; "
    "case 4u: return e != 255u && (e != 0u || m == 0u); default: return e == 0u && m != 0u; } }",
    "static float mc_sat01(float v) { return NANW(as_type<uint>(v)) ? 0.0f : v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }",
    "static float mc_rnd(float v, u32 rm) { return rm == 0u ? rint(v) : rm == 1u ? trunc(v) : rm == 2u ? floor(v) : rm == 3u ? ceil(v) : round(v); }",
    "static u64 mc_ext(u64 a, u32 sb, u32 sg) { if (sb < 64u) { a &= (1ul << sb) - 1ul; if (sg != 0u && (a >> (sb - 1u) & 1ul) != 0ul) a |= ~0ul << sb; } return a; }",
    "static u64 mc_fin(u64 r, u32 db, u32 dsg, u32 rb) { if (db < 64u) r &= (1ul << db) - 1ul; "
    "if (dsg != 0u && db < rb && (r >> (db - 1u) & 1ul) != 0ul) r |= ~0ul << db; if (rb < 64u) r &= (1ul << rb) - 1ul; return r; }",
    "static u64 mc_sati(u64 iv, u32 ssg, u32 db, u32 dsg, u32 rb) { u64 r; if (dsg != 0u) { "
    "s64 lo = db == 64u ? (s64)0x8000000000000000ul : -(1l << (db - 1u)), hi = db == 64u ? 0x7fffffffffffffffl : (1l << (db - 1u)) - 1l; s64 x = (s64)iv; "
    "if (ssg == 0u && iv > (u64)hi) x = hi; else if (x < lo) x = lo; else if (x > hi) x = hi; r = (u64)x; } "
    "else { u64 hi = db == 64u ? ~0ul : (1ul << db) - 1ul; r = (ssg != 0u && (s64)iv < 0l) ? 0ul : iv > hi ? hi : iv; } return mc_fin(r, db, dsg, rb); }",
    "static u64 mc_cvtfi(float v, u32 rm, u32 db, u32 dsg, u32 rb) { u64 r; if (NANW(as_type<uint>(v))) r = db == 64u ? 1ul << 63 : 0ul; else { v = mc_rnd(v, rm); "
    "if (dsg != 0u) { float lim = db == 64u ? 9223372036854775808.0f : (float)(1ul << (db - 1u)); "
    "r = v >= lim ? (db == 64u ? 0x7ffffffffffffffful : (1ul << (db - 1u)) - 1ul) : v < -lim ? 0ul - (1ul << (db - 1u)) : (u64)(s64)v; } "
    "else { float lim = db == 64u ? 18446744073709551616.0f : (float)(1ul << db); r = v <= 0.0f ? 0ul : v >= lim ? (db == 64u ? ~0ul : (1ul << db) - 1ul) : (u64)v; } } "
    "return mc_fin(r, db, dsg, rb); }",
    "static u32 mc_cvtff(float v, u32 rm, u32 irnd, u32 sat) { bool n = NANW(as_type<uint>(v)); if (irnd != 0u) v = mc_rnd(v, rm); if (sat != 0u) v = mc_sat01(v); "
    "return (irnd != 0u && n && sat == 0u) ? 0x7fffffffu : as_type<uint>(v); }",
    0};

/* The Metal Shading Language source of kernel f, launched with shared memory of shared_bytes in all (the module's
   static part and the launch's): text from malloc, with the kernel named mc_kernel. 0 if it is not translated, and
   why (room for 240 characters) says the reason. check: accesses of device memory are
   checked against the arena (a thread that leaves it is stopped and the launch fails; without, it reads and writes what is there). *frame: the bytes of frame memory a thread has. The caller holds
   MC_LOCK_MODULE (functions are decoded here). */
char *mc_msl_kernel(McFunc *f, u64 shared_bytes, int check, char *why, u64 *frame, void ***vars, u8 ***copies, int *nvars)
{
    Tr t;
    McFunc *path[64];
    int i, e;
    u64 lbytes = 0;
    memset(&t, 0, sizeof t);
    e = visit(&t, f, path, 0);
    if (!t.failed && e >= 0) {
        t.pbase = A16(t.fn[e].need);
        t.pcopy = param_escapes(f);
        lbytes = t.pcopy ? t.pbase + f->param_bytes : t.fn[e].need;
        t.check = check;
        /* memory is read as another type than it was written as (a doubleword copied, then a word of it read) */
        put(&t, "typedef uchar __attribute__((may_alias)) A_uchar;\ntypedef ushort __attribute__((may_alias)) A_ushort;\n"
                "typedef uint __attribute__((may_alias)) A_uint;\ntypedef ulong __attribute__((may_alias)) A_ulong;\n"
                "typedef float __attribute__((may_alias)) A_float;\ntypedef half __attribute__((may_alias)) A_half;\n");
        put(&t, check ? "#define BAD(o, n) ((o) > c.len - (n))\n" : "#define BAD(o, n) false\n");
        for (i = 0; prelude[i]; i++) {
            put(&t, prelude[i]);
            put(&t, "\n");
        }
        for (i = 0; i < t.nfn && !t.failed; i++)
            function(&t, i);
        putf(&t, "kernel void mc_kernel(device uchar *H [[buffer(0)]], constant uchar *P [[buffer(1)]], constant MU &u [[buffer(2)]],\n"
                 "                      device atomic_uint *E [[buffer(3)]], uint3 tid [[thread_position_in_threadgroup]],\n"
                 "                      uint3 cta [[threadgroup_position_in_grid]])\n{\n"
                 "    threadgroup ulong S_[%lu];\n    ulong L_[%lu];\n    MC c;\n",
             (shared_bytes + 15) / 8, (lbytes + 15) / 8);
        if (t.pcopy)
            putf(&t, "    for (uint i = 0u; i < %luu; i++) ((thread uchar *)L_)[%uu + i] = P[i];\n", f->param_bytes, t.pbase);
        putf(&t, "    c.H = H; c.P = P; c.L = (thread uchar *)L_; c.S = (threadgroup uchar *)S_; c.E = E; c.base = u.base; c.len = u.len;\n"
                 "    c.shsz = %luu; c.cf = 0u; c.dead = 0u; c.dynsh = u.dynsh; c.totsh = u.totsh; c.tid = tid; c.cta = cta;\n"
                 "    c.ntid = uint3(u.block[0], u.block[1], u.block[2]); c.ncta = uint3(u.grid[0], u.grid[1], u.grid[2]);\n"
                 "    c.lin = tid.x + tid.y * u.block[0] + tid.z * u.block[0] * u.block[1];\n    f%d(c, 0u);\n}\n",
             shared_bytes, e);
        if (frame)
            *frame = lbytes;
    }
    free(t.fn);
    if (t.failed || e < 0) {
        free(t.p);
        free(t.gv);
        free(t.gsh);
        if (why)
            strcpy(why, t.failed ? t.why : "internal error");
        return 0;
    }
    *vars = (void **)t.gv;
    *copies = t.gsh;
    *nvars = t.ngv;
    return t.p;
}
#endif

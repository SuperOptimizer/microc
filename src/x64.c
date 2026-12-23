/* x86-64 backend: instruction selection, frame layout, encoding.
   Calling convention: System V AMD64. Records are classified by the front
   end (parse.c): what goes in registers arrives here as scalar arguments,
   what goes in memory as an OP_BYVAL argument or a block parameter.
   Machine instructions are kept in three-address form with virtual
   registers until they are encoded; the encoder makes the two-address
   forms and reads spilled operands from the frame. */
#include "mir.h"
#include "x86i.h"
#include "../sass/remark.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

/* physical register ids: 0..15 as the processor numbers them, 32..63 = xmm0..xmm31 */
enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
#define XMM0 32
#define XMM16 (XMM0 + 16) /* xmm16-xmm31: named by EVEX encodings only (AVX-512), allocated where opt_x64_xmm16 says */
#define XHI(r) ((r) != NOREG && (r) >= XMM16 && (r) < VREG0)
#define XHI_MASK ((u64)0xffff << XMM16)
#define SCR0 R10 /* never allocated: for spilled operands and long sequences */
#define SCR1 R11
#define FSCR0 (XMM0 + 14)
#define FSCR1 (XMM0 + 15)
#define FSCR2 (XMM0 + 13) /* a third, for the vector instructions that read three registers */
#define NOSLOT 0xffffffffU
#define ARGSLOT 0xfffffffeU /* pseudo slot: the incoming stack argument area */
#define BIT(r) ((u64)1 << (r))

/* MIns.flags (bit 0 is MF_CALL) */
#define XF_SLOT 2      /* memory operand: sym is a stack slot (or ARGSLOT), imm the offset in it */
#define XF_SYM 4       /* memory operand: sym is an object symbol, imm the offset from it */
#define XF_SCALE(f) ((f) >> 4 & 3) /* log2 of the index scale */
#define XF_SCALE_SHIFT 4

/* an opcode: the byte, then what goes before it */
#define O_0F 0x100       /* the 0f escape */
#define O_66 0x660000    /* a prefix */
#define O_F2 0xf20000
#define O_F3 0xf30000
#define O_B8R 0x1000000  /* the reg field names a byte register */
#define O_B8M 0x2000000  /* the r/m field names a byte register */
#define O_38 0x4000000   /* 0f 38 (SSSE3, SSE4.1) */
#define O_3A 0x8000000   /* 0f 3a */

/* parameter kinds beyond the IT_* codes (Func.param_ty), set by the front end */
#define PT_BLK 0x80  /* the parameter is a block on the stack that starts here; its value is the address */
#define PT_PAD 0x40  /* eight more bytes of the block before */
#define PT_A16 0x20  /* with PT_BLK: the block is aligned to 16 bytes */

enum {
    X_MOV, X_MOVI, X_FMOVI, X_LEA, X_SLOTADDR,
    X_LEAX,                  /* d = s0 + (s1 << imm), imm 1..3 */
    X_ADD, X_SUB, X_IMUL, X_AND, X_OR, X_XOR,
    X_ADDI, X_IMULI, X_ANDI, X_ORI, X_XORI,
    X_SHL, X_SHR, X_SAR,     /* the count is in rcx */
    X_SHLI, X_SHRI, X_SARI, X_RORI,
    X_NEG, X_NOT, X_BSWAP, X_BSF, X_CLZ,
    X_POPCNT, /* d = the number of bits set in s0 (popcnt: -mpopcnt, -march=x86-64-v2 and up) */
    X_CQO,                   /* rdx = the sign of rax */
    X_IDIV, X_DIV,           /* rdx:rax by s0; quotient to rax, remainder to rdx */
    X_MULH, X_IMULH,         /* rdx = the high half of rax * s0 */
    X_MOVSX8, X_MOVSX16, X_MOVZX8, X_MOVZX16, X_MOVSXD, X_MOVZXD,
    X_CMP, X_CMPI, X_TEST, X_TESTI, X_FCMP,
    X_SETCC, X_CMOV, X_FSEL, /* d = cc ? s0 : s1 */
    X_LOAD,                  /* d = [s0 + s1 * scale + imm]; cc = access kind */
    X_STORE,                 /* [s1 + s2 * scale + imm] = s0 */
    X_STOREI,                /* [s1 + s2 * scale + (i32)imm] = imm >> 32 */
    X_ADDM, X_SUBM, X_IMULM, X_ANDM, X_ORM, X_XORM, /* d = s0 op [s1 + s2 * scale + imm] */
    X_FADDM, X_FSUBM, X_FMULM, X_FDIVM,
    X_CMPM,                  /* s0 with [s1 + s2 * scale + imm]; cc: the memory operand is the left one */
    X_CMPMI,                 /* [s1 + s2 * scale + (i32)imm] with imm >> 32; cc = access kind */
    X_RMW,                   /* [s1 + s2 * scale + imm] op= s0; cc = access kind, w = which (the processor's number: */
    X_RMWI,                  /* [s1 + s2 * scale + (i32)imm] op= imm >> 32                0 add 1 or 4 and 5 sub 6 xor) */
    X_FADD, X_FSUB, X_FMUL, X_FDIV, X_FNEG,
    X_FMAX, X_FMIN,          /* maxss / minss d = s0 > s1 ? s0 : s1 (s1 if unordered): C's a > b ? a : b exactly */
    X_SITOF, X_UITOF, X_FTOSI, X_FTOUI, X_FCVT, /* cc: the source is 64 bits wide */
    X_BITCAST,               /* movd / movq between the register files; cc: to a floating-point register */
    X_JMP, X_JCC, X_CALL, X_CALLR, X_TAIL, X_RET,
    X_ALLOCA, X_FRAMEADDR, X_TLS,
    X_ATOMIC,                /* read-modify-write of [rdi] with rsi (and rdx); imm as the callee of an IF_ATOMIC call; old value to rax */
    X_MFENCE, X_UD2,
    X_VASAVE,                /* variadic function: the argument registers go to slot sym */
    X_ASM,                   /* inline assembly: imm = index of the AsmStmt */
    X_DEFREG,                /* no code: d is written by the instruction before */
    /* 128-bit vectors (SSE2, SSE4.1 where opt_x64_sse41 allows), from opt_vec.c. Vector registers are never spilled. */
    X_VBIN,   /* d = s0 op s1: imm = the opcode (O_* bits), with an immediate byte imm >> 32 & 0xff if bit 40 is set; w: they commute */
    X_VUN,    /* d = op s0 (op d, s0 [, imm8], d not read): imm as for X_VBIN */
    X_VSHI,   /* d = s0 shifted: imm = the opcode, cc = its /digit, sym = the count */
    X_VSEL,   /* d = s0 ? s1 : s2, bit by bit */
    X_VPAIR,  /* d = the general registers s0 (low half) and s1 (high half) */
    X_VSPLAT, /* d = the scalar s0 (w: in an xmm register) in every lane; cc = lane kind */
    X_VSUM,   /* scalar d = the lanes of s0 combined; cc = lane kind, imm = OP_VSUM's flags */
    X_VLD,    /* d = [s0 + s1]; w: four elements of the narrow kind cc there, widened to 32 bits */
    X_VST,    /* [s1 + s2] = s0; w: its four 32-bit lanes narrowed to the kind cc */
    X_VONES,  /* d = all ones (imm 1: all zeros) */
    X_VGATH,  /* d = four elements of kind cc at s0 + (lane k of s1) << sym, each widened to 32 bits (SSE4.1) */
    X_FUN,    /* scalar d = a function of the scalar s0, done in line (sel_math): cc says how, imm the opcode */
    /* vectors (AVX, AVX2, F16C, BMI2): a register's width is its class (VC_V128, VC_V256) */
    X_VEX,                   /* one VEX instruction: imm = encoding (x86i.h) | bit 32: an immediate byte, bits 40-47;
                                w = form (XF_*); d the result, s0 s1 s2 the sources in the form's order */
    X_VEXM,                  /* one VEX instruction with a memory operand [s1 + s2 * scale + (i32)imm], encoding imm >> 32,
                                immediate byte cc if w & 2; w & 1: it writes memory from s0, else d = what it reads
                                (w & 4: with s0 as vvvv) */
    X_YZERO, X_YONES,        /* d = all zeros, all ones */
    X_YSIGN,                 /* d = the sign bit of each lane of kind cc */
    X_YSPLAT,                /* d = s0 in every lane of kind cc; w: 256 bits */
    X_YMOVLO,                /* d = the low 128 bits of s0, the rest zero */
    X_GATHER,                /* d = gather [s1 + s2 * cc] under the mask in FSCR1 (w: a mask was set; else all), merged
                                into s0 (or zero); imm = encoding */
    X_CPUID,                 /* rax = register cc of cpuid(imm, imm >> 32) */
    X_RAW,                   /* the bytes of imm, most significant first */
    X_PREFETCH,              /* prefetch [s0 + s1 * scale + imm] with hint digit cc */
    X_KMOVK,                 /* k1 = the general register s0 (kmovw), for the next instruction's mask */
    X_KTEST                  /* general d = the mask of vptestm (encoding imm) on s0, s1: k1, then kmov of cc bytes */
};

/* conditions: the processor's own, then two that take two tests after a
   floating point comparison (equal: ZF and not PF; not equal: the opposite) */
enum { CC_O, CC_NO, CC_B, CC_AE, CC_E, CC_NE, CC_BE, CC_A, CC_S, CC_NS, CC_P, CC_NP, CC_L, CC_GE, CC_LE, CC_G,
       CC_FEQ, CC_FNE };

static const MTarget target = {
    { 0xf3cfUL,               /* rax rcx rdx rbx rsi rdi r8 r9 r12-r15 */
      0x1fffUL << 32 },       /* xmm0-xmm12 */
    0x3c7UL | (0xffffffffUL << 32), /* rax rcx rdx rsi rdi r8 r9; every xmm */
    X_MOV,
    XHI_MASK, 0
};

static void cs_try(const MTarget *t);

static int vex3; /* scalar float arithmetic as AVX's three-operand instructions (-mavx; MCC_NOVEX3: the SSE ones) */

static const u8 arg_gr[6] = { RDI, RSI, RDX, RCX, R8, R9 };

static Func *f;
static Obj *obj;
static MFunc mf;
static u32 *uses;      /* per IR value: number of uses */
static u32 *vuses;     /* ... of them as a value (not the condition of a branch or a select) */
#define FUSE_CMP 1   /* a comparison used only as a condition: whoever uses it sets the flags */
#define FUSE_OFF 2   /* add of a constant folded into an address */
#define FUSE_IDX 3   /* add of an index register folded into an address */
#define FUSE_SKIP 4  /* shift that is the scale of a folded index */
#define FUSE_MOV 5   /* extension made redundant by changing the load it reads */
#define FUSE_LOAD 6  /* load that is the memory operand of its one user */
#define FUSE_TEST 9  /* and whose result only says zero or not: a test where that is asked */
#define FUSE_RMW 8   /* operation on a loaded value, stored back: done in memory by the store */
#define FUSE_ALIAS 7 /* truncation or extension that is its operand's register, unchanged */
#define FUSE_BR2 10  /* an and / or of comparisons that only decides a branch: one conditional branch per comparison */
#define BR2_MAX 8     /* (at most so many comparisons) */
#define FUSE_DIVR 11 /* quotient or remainder that an earlier division of the same operands in its block also gave */
#define FUSE_FMA 12  /* a product that its one user, a sum or difference, takes into one vfmadd (-ffp-contract) */
#define FUSE_BZHI 13 /* (1 << n) - 1 and its shift, used once, by an and: BMI2 bzhi there */
static u32 br2_leaves(u32 v, int op, u32 *lv, u32 n, int check, u32 blk);
static u32 div_pair(u32 v, int first);
#define FUSE_NOT 0x80 /* while counting uses: the value is used as a value */
#define LOAD_SIGNED32 11 /* access kind, here only: a 32-bit load that sign-extends to 64 bits */
static u8 *fused;
static u8 *fma_sum; /* per IR value: a sum or difference that takes its product into a vfmadd */
static u32 *cache_reg; /* per floating IR value: register holding it ... */
static u32 *cache_blk; /* ... in this block */
static u32 cur_blk;
static u32 *blk_index; /* IR block -> layout index */
static u32 *layout;    /* layout index -> IR block */
static u32 nlayout;
static u32 outargs;     /* bytes of outgoing stack arguments */
static u32 named_stack; /* bytes of incoming named stack arguments */
static u32 sym_memcpy, sym_memset, sym_tlsga;
static int via_got(u32 sym);
static Obj *sym_obj_owner;
static u32 fconst_sym(u64 bits, u32 size);
static int has_calls, uses_args, uses_fp, uses_alloca;
static u32 ret_slot;  /* where a record returned in registers is put together */
static u32 sret_slot; /* where the address of a record returned in memory is kept */
static u32 va_slot;   /* variadic function: the register save area */
static u32 *alink;    /* inline assembly call -> its first OP_ASMOUT -> the next; made when first needed */
static u64 asm_saved; /* registers written by inline assembly */
static u32 fn_serial;
/* -g: the source location of each machine instruction, and of the IR instruction being selected */
static u32 *mloc, capmloc, sel_loc;

/* ---- machine IR construction ---- */

static MIns *emit(int op, int w, u32 d, u32 s0, u32 s1)
{
    MIns *i;
    if (mf.n == mf.cap) {
        mf.cap = mf.cap ? mf.cap * 2 : 1024;
        mf.ins = (MIns *)xrealloc(mf.ins, mf.cap * sizeof(MIns));
    }
    if (opt_debug) {
        if (mf.n >= capmloc) {
            capmloc = mf.cap;
            mloc = (u32 *)xrealloc(mloc, capmloc * sizeof(u32));
        }
        mloc[mf.n] = sel_loc;
    }
    i = &mf.ins[mf.n++];
    i->op = (u16)op;
    i->w = (u8)w;
    i->cc = 0;
    switch (op) { /* the two-address ones: allocation hints */
    case X_ADD: case X_IMUL: case X_AND: case X_OR: case X_XOR: case X_FADD: case X_FMUL:
        i->flags = MF_TIED | MF_COMMUT;
        break;
    case X_FMAX: case X_FMIN:
        i->flags = MF_TIED | MF_NOTS1;
        break;
    case X_SUB: case X_FSUB: case X_FDIV: case X_ADDI: case X_ANDI: case X_ORI: case X_XORI:
    case X_SHL: case X_SHR: case X_SAR: case X_SHLI: case X_SHRI: case X_SARI: case X_RORI:
    case X_NEG: case X_NOT: case X_BSWAP: case X_FNEG:
    case X_ADDM: case X_SUBM: case X_IMULM: case X_ANDM: case X_ORM: case X_XORM:
    case X_FADDM: case X_FSUBM: case X_FMULM: case X_FDIVM:
        i->flags = MF_TIED;
        break;
    default:
        i->flags = 0;
    }
    i->d = d;
    i->s0 = s0;
    i->s1 = s1;
    i->s2 = NOREG;
    i->sym = NOSLOT;
    i->imm = 0;
    i->pmask = 0;
    return i;
}

static u32 new_vreg(int cls)
{
    if (mf.nvreg == mf.capvreg) {
        mf.capvreg = mf.capvreg ? mf.capvreg * 2 : 1024;
        mf.vclass = (u8 *)xrealloc(mf.vclass, mf.capvreg);
    }
    mf.vclass[mf.nvreg] = (u8)cls;
    return VREG0 + mf.nvreg++;
}

static int is_fp(int ty)
{
    return ty == IT_F32 || ty == IT_F64;
}

/* register class bits beyond the one ra.c reads (bit 0: an xmm register) */
/* register classes: bit 0 an xmm register; bit 1 all 128 bits of it matter, bit 3 all 256; bit 4 it may be spilled (ra.c
   keeps a vector without it in a register whatever it costs: sel_vec's legacy SSE code has no spill slots) */
#define VC_V128 2
#define VC_V256 (2 | 8)
#define VC_V512 (2 | 8 | 32)
#define VC_SPILL 16
static int fn_avx;  /* the function is compiled for AVX, or uses intrinsics or 256-bit vectors (VEX code anyway) */
static int fn_vex; /* fn_avx, and legacy SSE encodings are written as VEX too (legacy_vex) */
static int vlegacy; /* the function has 128-bit operations in sel_vec's legacy SSE: its 128-bit vectors are not spilled */

static int is_vec(int ty)
{
    return ty == IT_V128 || ty == IT_V256 || ty == IT_V512;
}

/* held in an xmm register */
static int is_xmm(int ty)
{
    return is_fp(ty) || is_vec(ty);
}

static int cls_of(int ty)
{
    return ty == IT_V512 ? 1 | VC_V512 | VC_SPILL : ty == IT_V256 ? 1 | VC_V256 | VC_SPILL : ty == IT_V128 ? 1 | VC_V128 | (vlegacy ? 0 : VC_SPILL) : is_fp(ty);
}

static int is_w(int ty)
{
    return ty == IT_I64 || ty == IT_F64;
}

static int fits32(i64 v)
{
    return v >= -0x7fffffffL - 1 && v <= 0x7fffffffL;
}

/* The integer constant v as an instruction of its type would see it. */
static int const_of(u32 v, i64 *c)
{
    u64 u;
    if (!ir_is_const(f, v, &u))
        return 0;
    *c = f->ins[v].ty == IT_I64 ? (i64)u : (i64)(i32)(u32)u;
    return 1;
}

/* Materialise a floating value into register d. */
static void sel_splat_const(u32 v, u32 d);

static void materialise(u32 v, u32 d)
{
    Ins *i = &f->ins[v];
    MIns *m;
    switch (i->op) {
    case OP_CONST:
        if (is_vec(i->ty)) {
            emit(X_YZERO, 0, d, NOREG, NOREG); /* the one vector constant */
            break;
        }
        m = emit(X_MOVI, i->ty == IT_I64, d, NOREG, NOREG);
        m->imm = (i64)((u64)i->a | ((u64)i->b << 32));
        break;
    case OP_FCONST:
        m = emit(X_FMOVI, i->ty == IT_F64, d, NOREG, NOREG);
        m->imm = (i64)((u64)i->a | ((u64)i->b << 32));
        break;
    case OP_VSPLAT:
        sel_splat_const(v, d);
        break;
    case OP_ADDR:
        m = emit(X_LEA, 1, d, NOREG, NOREG);
        m->sym = i->a;
        m->imm = (i32)i->b;
        m->cc = (u8)via_got(i->a);
        break;
    case OP_SLOT:
        m = emit(X_SLOTADDR, 1, d, NOREG, NOREG);
        m->sym = i->a;
        m->imm = (i32)i->b;
        break;
    default:
        emit(X_MOV, 1, d, VREG0 + v, NOREG);
        break;
    }
}

/* A splat of a constant: a broadcast from read-only data (sel_splat_const). */
static int is_const_splat(u32 v)
{
    Ins *i = &f->ins[v];
    int op;
    if (i->op != OP_VSPLAT)
        return 0;
    op = f->ins[i->a].op;
    return op == OP_CONST || op == OP_FCONST;
}

static int is_floating(u32 v)
{
    int op = f->ins[v].op;
    return op == OP_CONST || op == OP_FCONST || op == OP_ADDR || op == OP_SLOT;
}

/* A read-only data symbol holding the n bytes at p (n = 1, 2, 4 or 8), shared by equal constants. */
static u32 const_sym(const u8 *p, u32 n)
{
    static u32 csym[64], cn;
    u32 k;
    u64 off;
    Buf *sec = &obj->sec[SEC_CONST];
    for (k = 0; k < cn; k++) {
        ObjSym *s;
        if (csym[k] >= obj->nsyms)
            continue;
        s = &obj->syms[csym[k]];
        if (s->sec == SEC_CONST && !s->name && s->dsize == n && s->value + n <= sec->len &&
            memcmp(sec->p + s->value, p, n) == 0)
            return csym[k];
    }
    off = obj_reserve(obj, SEC_CONST, n, n);
    buf_put(sec, p, n);
    k = obj_add_sym(obj, 0, SEC_CONST, off, 0);
    obj->syms[k].dsize = n;
    if (cn == 64)
        cn = 0;
    csym[cn++] = k;
    return k;
}


/* -fPIC: is the address of the symbol read from its slot in the table of addresses? Every named symbol that other
   objects can see, since the program or an object loaded earlier may define the name too and then theirs is meant
   (and the executable may hold a copy of our data); a static or hidden one is this object's own. */
static int via_got(u32 sym)
{
    ObjSym *s;
    if (!opt_pic || sym >= obj->nsyms)
        return 0;
    s = &obj->syms[sym];
    if (s->hidden == 2 || s->hidden == 3 || (opt_vis_hidden && s->hidden != 4 && s->sec < 0xfff0))
        return 0;
    return s->name && (s->global || s->weak);
}

/* The register holding IR value v. */
static u32 reg_of(u32 v)
{
    u32 r;
    while (fused[v] == FUSE_ALIAS)
        v = f->ins[v].a;
    if (!is_floating(v))
        return VREG0 + v;
    if (cache_blk[v] == cur_blk)
        return cache_reg[v];
    r = new_vreg(cls_of(f->ins[v].ty));
    materialise(v, r);
    cache_blk[v] = cur_blk;
    cache_reg[v] = r;
    return r;
}

/* Copy IR value v into register d (which may be physical). */
static void move_to(u32 d, u32 v)
{
    while (fused[v] == FUSE_ALIAS)
        v = f->ins[v].a;
    if (is_floating(v))
        materialise(v, d);
    else
        emit(X_MOV, 1, d, VREG0 + v, NOREG);
}

static const u8 mem_bytes[] = { 1, 1, 2, 2, 4, 8, 4, 8, 16, 32, 64, 4 };

typedef struct Addr {
    u32 base;  /* register or NOREG */
    u32 idx;   /* index register or NOREG */
    u32 sym;   /* slot or symbol, by flags */
    i64 off;
    u8 flags;  /* XF_SLOT, XF_SYM, scale */
} Addr;

/* The address v as a memory operand. */
static void addr_of(u32 v, Addr *a)
{
    Ins *i = &f->ins[v];
    i64 c;
    a->base = a->idx = NOREG;
    a->sym = NOSLOT;
    a->off = 0;
    a->flags = 0;
    while (fused[v] == FUSE_ALIAS) {
        v = i->a;
        i = &f->ins[v];
    }
    if (fused[v] == FUSE_IDX) {
        u32 x = i->a, y = i->b;
        if (fused[x] == FUSE_SKIP) {
            x = i->b;
            y = i->a;
        }
        if (fused[y] != FUSE_SKIP && fused[x] != FUSE_OFF && f->ins[x].op != OP_SLOT &&
            (fused[y] == FUSE_OFF || f->ins[y].op == OP_SLOT)) {
            x = i->b; /* the one with a constant part is the base */
            y = i->a;
        }
        /* the base: a local, or a register, and constants added to it that are there for addresses only */
        while (fused[x] == FUSE_OFF && const_of(f->ins[x].b, &c)) {
            a->off += c;
            x = f->ins[x].a;
        }
        if (f->ins[x].op == OP_SLOT) {
            a->flags = XF_SLOT;
            a->sym = f->ins[x].a;
            a->off += (i32)f->ins[x].b;
        } else {
            a->base = reg_of(x);
        }
        if (fused[y] == FUSE_SKIP) {
            u64 sh = 0;
            ir_is_const(f, f->ins[y].b, &sh);
            a->flags |= (u8)(sh << XF_SCALE_SHIFT);
            y = f->ins[y].a;
        }
        a->idx = reg_of(y);
        return;
    }
    if (i->op == OP_SLOT) {
        a->flags = XF_SLOT;
        a->sym = i->a;
        a->off = (i32)i->b;
    } else if (i->op == OP_ADDR && cache_blk[v] != cur_blk && !via_got(i->a)) {
        a->flags = XF_SYM;
        a->sym = i->a;
        a->off = (i32)i->b;
    } else if (fused[v] == FUSE_OFF && const_of(i->b, &c)) {
        Ins *b = &f->ins[i->a];
        a->off = c;
        if (b->op == OP_SLOT) {
            a->flags = XF_SLOT;
            a->sym = b->a;
            a->off += (i32)b->b;
        } else if (b->op == OP_ADDR && fits32(a->off + (i32)b->b) && !via_got(b->a)) {
            a->flags = XF_SYM;
            a->sym = b->a;
            a->off += (i32)b->b;
        } else {
            a->base = reg_of(i->a);
        }
    } else {
        a->base = reg_of(v);
    }
}

static void set_mem(MIns *m, const Addr *a)
{
    m->sym = a->sym;
    m->imm = a->off;
    m->flags = (u8)((m->flags & (MF_TIED | MF_COMMUT | MF_NOTS1)) | a->flags);
}

static void emit_load(u32 d, const Addr *a, int mem)
{
    MIns *m = emit(X_LOAD, 0, d, a->base, a->idx);
    m->cc = (u8)mem;
    set_mem(m, a);
}

static void emit_store(u32 val, const Addr *a, int mem)
{
    MIns *m = emit(X_STORE, 0, NOREG, val, a->base);
    m->s2 = a->idx;
    m->cc = (u8)mem;
    set_mem(m, a);
}

static void emit_store_imm(i64 val, const Addr *a, int mem)
{
    MIns *m = emit(X_STOREI, 0, NOREG, NOREG, a->base);
    m->s2 = a->idx;
    m->cc = (u8)mem;
    set_mem(m, a);
    m->imm = (i64)(((u64)val << 32) | (u32)a->off);
}

static void slot_addr(Addr *a, u32 slot, i64 off)
{
    a->base = a->idx = NOREG;
    a->flags = XF_SLOT;
    a->sym = slot;
    a->off = off;
}

static void reg_addr(Addr *a, u32 base, i64 off)
{
    a->base = base;
    a->idx = NOREG;
    a->flags = 0;
    a->sym = NOSLOT;
    a->off = off;
}

static int is_compare(int op)
{
    return (op >= OP_EQ && op <= OP_UGE) || (op >= OP_FEQ && op <= OP_FGE);
}

/* the flags of a & b, for an and that is not made into a value */
static void emit_test(u32 v)
{
    Ins *i = &f->ins[v];
    int w = i->ty == IT_I64;
    i64 c;
    MIns *m;
    if (const_of(i->b, &c) && fits32(c)) {
        m = emit(X_TESTI, w, NOREG, reg_of(i->a), NOREG);
        m->imm = c;
    } else {
        u32 ra = reg_of(i->a);
        emit(X_TEST, w, NOREG, ra, reg_of(i->b));
    }
}

static void emit_cmp_mem_imm(const Addr *a, int mem, i64 val)
{
    MIns *m = emit(X_CMPMI, mem == M_64, NOREG, NOREG, a->base);
    m->s2 = a->idx;
    m->cc = (u8)mem;
    set_mem(m, a);
    m->imm = (i64)(((u64)val << 32) | (u32)a->off);
}

/* Emits the flag-setting instruction for compare v; returns the condition. */
static int emit_compare(u32 v)
{
    Ins *i = &f->ins[v];
    int ty = f->ins[i->a].ty;
    i64 c;
    MIns *m;
    if (is_fp(ty)) {
        u32 ra = reg_of(i->a), rb = reg_of(i->b);
        switch (i->op) {
        case OP_FEQ: emit(X_FCMP, ty == IT_F64, NOREG, ra, rb); return CC_FEQ;
        case OP_FNE: emit(X_FCMP, ty == IT_F64, NOREG, ra, rb); return CC_FNE;
        case OP_FLT: emit(X_FCMP, ty == IT_F64, NOREG, rb, ra); return CC_A;
        case OP_FLE: emit(X_FCMP, ty == IT_F64, NOREG, rb, ra); return CC_AE;
        case OP_FGT: emit(X_FCMP, ty == IT_F64, NOREG, ra, rb); return CC_A;
        default: emit(X_FCMP, ty == IT_F64, NOREG, ra, rb); return CC_AE;
        }
    }
    if (fused[i->a] == FUSE_LOAD || fused[i->b] == FUSE_LOAD) {
        int left = fused[i->a] == FUSE_LOAD;
        Ins *l = &f->ins[left ? i->a : i->b];
        Addr a;
        if (left && const_of(i->b, &c)) {
            addr_of(l->a, &a);
            emit_cmp_mem_imm(&a, l->mem, c);
        } else {
            u32 r = reg_of(left ? i->b : i->a);
            addr_of(l->a, &a);
            m = emit(X_CMPM, ty == IT_I64, NOREG, r, a.base);
            m->s2 = a.idx;
            m->cc = (u8)left;
            set_mem(m, &a);
        }
    } else if (const_of(i->b, &c) && c == 0 && fused[i->a] == FUSE_TEST) {
        emit_test(i->a);
    } else if (const_of(i->b, &c) && fits32(c)) {
        if (c == 0) {
            u32 r = reg_of(i->a);
            emit(X_TEST, ty == IT_I64, NOREG, r, r);
        } else {
            m = emit(X_CMPI, ty == IT_I64, NOREG, reg_of(i->a), NOREG);
            m->imm = c;
        }
    } else {
        u32 ra = reg_of(i->a);
        emit(X_CMP, ty == IT_I64, NOREG, ra, reg_of(i->b));
    }
    switch (i->op) {
    case OP_EQ: return CC_E;
    case OP_NE: return CC_NE;
    case OP_SLT: return CC_L;
    case OP_SLE: return CC_LE;
    case OP_SGT: return CC_G;
    case OP_SGE: return CC_GE;
    case OP_ULT: return CC_B;
    case OP_ULE: return CC_BE;
    case OP_UGT: return CC_A;
    }
    return CC_AE;
}

/* The flags for "v is not zero", v a value or a fused comparison; returns the condition. */
static int emit_cond(u32 v)
{
    u32 r;
    if (fused[v] == FUSE_CMP)
        return emit_compare(v);
    if (fused[v] == FUSE_LOAD) {
        Addr a;
        addr_of(f->ins[v].a, &a);
        emit_cmp_mem_imm(&a, f->ins[v].mem, 0);
        return CC_NE;
    }
    if (fused[v] == FUSE_TEST) {
        emit_test(v);
        return CC_NE;
    }
    r = reg_of(v);
    emit(X_TEST, f->ins[v].ty == IT_I64, NOREG, r, r);
    return CC_NE;
}

/* Does an instruction of this kind leave the upper half of its register clear? */
static int clean32(int op)
{
    return (op >= OP_ADD && op <= OP_ZEXT16) || op == OP_FTOSI || op == OP_FTOUI || op == OP_LOAD;
}

/* ---- calling convention ---- */

#define LOC_STACK 0x40000000U /* flag: the rest is a stack offset */
#define LOC_NONE 0xffffffffU
#define AK_INT 0
#define AK_FP 1
#define AK_BLK 2  /* a block of bsize bytes on the stack */
#define AK_SKIP 3 /* not passed */

static u8 *a_kind;
static u32 *a_size, *a_loc, a_cap;

static void args_reserve(u32 n)
{
    if (n <= a_cap)
        return;
    a_cap = n * 2;
    a_kind = (u8 *)xrealloc(a_kind, a_cap);
    a_size = (u32 *)xrealloc(a_size, a_cap * sizeof(u32));
    a_loc = (u32 *)xrealloc(a_loc, a_cap * sizeof(u32));
}

/* Assigns locations to the n arguments described by a_kind and a_size (the
   size of a block; bit 31: it is aligned to 16 bytes); returns the stack
   bytes used. *nfr gets the number of xmm registers taken. */
static u32 abi_assign(u32 n, u32 *nfr_out)
{
    u32 ngr = 0, nfr = 0, stack = 0, k;
    for (k = 0; k < n; k++) {
        switch (a_kind[k]) {
        case AK_SKIP:
            a_loc[k] = LOC_NONE;
            break;
        case AK_BLK:
            if (a_size[k] >> 31)
                stack = (u32)align_up(stack, 16);
            a_loc[k] = LOC_STACK | stack;
            stack += (u32)align_up(a_size[k] & 0x7fffffffU, 8);
            break;
        case AK_FP:
            if (nfr < 8) {
                a_loc[k] = XMM0 + nfr++;
            } else {
                a_loc[k] = LOC_STACK | stack;
                stack += 8;
            }
            break;
        default:
            if (ngr < 6) {
                a_loc[k] = arg_gr[ngr++];
            } else {
                a_loc[k] = LOC_STACK | stack;
                stack += 8;
            }
        }
    }
    if (nfr_out)
        *nfr_out = nfr;
    return (u32)align_up(stack, 16);
}

static int ty_mem(int ty)
{
    return ty == IT_I64 ? M_64 : ty == IT_F32 ? M_F32 : ty == IT_F64 ? M_F64 : ty == IT_V128 ? M_V128 : ty == IT_V256 ? M_V256 : ty == IT_V512 ? M_V512 : M_32;
}

static u32 runtime_sym(const char *name, u32 *cache)
{
    if (sym_obj_owner != obj) {
        sym_obj_owner = obj;
        sym_memcpy = sym_memset = sym_tlsga = NOSLOT;
    }
    if (*cache == NOSLOT)
        *cache = obj_add_sym(obj, intern_cstr(name), SEC_UNDEF, 0, 1);
    return *cache;
}

/* A floating constant (size 4 or 8), or a sign mask (16: the 8 bytes twice), in the constant section: a movss / movsd or
   an arithmetic operand from there is one instruction where mov imm + movd were two and took a general register */
static u32 fconst_sym(u64 bits, u32 size)
{
    u8 b[16];
    u32 k;
    for (k = 0; k < 16; k++)
        b[k] = (u8)(bits >> (8 * (k & 7)));
    return const_sym(b, size);
}

/* memcpy(dst, src, size) or memset(dst, 0, size); the addresses are in registers already or are IR values */
static void runtime_call(u32 sym, u32 dreg, u32 dv, u32 sreg, u32 sv, int has_src, u32 size)
{
    MIns *m;
    if (dreg != NOREG)
        emit(X_MOV, 1, RDI, dreg, NOREG);
    else
        move_to(RDI, dv);
    if (!has_src) {
        m = emit(X_MOVI, 0, RSI, NOREG, NOREG);
        m->imm = 0;
    } else if (sreg != NOREG) {
        emit(X_MOV, 1, RSI, sreg, NOREG);
    } else {
        move_to(RSI, sv);
    }
    m = emit(X_MOVI, 1, RDX, NOREG, NOREG);
    m->imm = size;
    m = emit(X_CALL, 0, NOREG, NOREG, NOREG);
    m->sym = sym;
    m->flags = MF_CALL;
    m->pmask = BIT(RDI) | BIT(RSI) | BIT(RDX);
    has_calls = 1;
}

/* Copies (or with no source clears) size bytes, a doubleword at a time and then the rest. */
static void block_move(const Addr *d, const Addr *s, u32 size)
{
    u32 off = 0, t = NOREG;
    if (s)
        t = new_vreg(0);
    while (size) {
        u32 n = size >= 8 ? 8 : size >= 4 ? 4 : size >= 2 ? 2 : 1;
        int mem = n == 8 ? M_64 : n == 4 ? M_32 : n == 2 ? M_16U : M_8U;
        Addr da = *d, sa;
        da.off += off;
        if (s) {
            sa = *s;
            sa.off += off;
            emit_load(t, &sa, mem);
            emit_store(t, &da, mem);
        } else {
            emit_store_imm(0, &da, mem);
        }
        off += n;
        size -= n;
    }
}

static void plain_addr(u32 v, Addr *a)
{
    Ins *i = &f->ins[v];
    if (i->op == OP_SLOT)
        slot_addr(a, i->a, (i32)i->b);
    else
        reg_addr(a, reg_of(v), 0);
}

static void sel_block_op(u32 v)
{
    Ins *i = &f->ins[v];
    u32 size = i->c;
    Addr d, s;
    int copy = i->op == OP_MEMCPY;

    if (size == 0)
        return;
    if (size > 64) {
        if (copy)
            runtime_call(runtime_sym("memcpy", &sym_memcpy), NOREG, i->a, NOREG, i->b, 1, size);
        else
            runtime_call(runtime_sym("memset", &sym_memset), NOREG, i->a, NOREG, 0, 0, size);
        return;
    }
    plain_addr(i->a, &d);
    if (copy)
        plain_addr(i->b, &s);
    block_move(&d, copy ? &s : 0, size);
}

static void sel_asm(u32 v);

/* Atomic operations. Loads and stores are ordinary ones (a store that must
   be seen in order is followed by a fence). The others work in fixed
   registers: the address in rdi, the operand in rsi (compare and swap: the
   expected value in rax, the new one in rdx), and the old value comes back in rax. */
static void sel_atomic(u32 v)
{
    Ins *i = &f->ins[v];
    u32 code = f->ins[i->c].a, kind = code & 255, lg = code >> 8 & 3, d = VREG0 + v;
    int relaxed = (int)(code >> 12 & 1), mem = lg == 0 ? M_8U : lg == 1 ? M_16U : lg == 2 ? M_32 : M_64;
    MIns *m;
    Addr a;
    u32 r;

    switch (kind) {
    case ATOM_FENCE:
        emit(X_MFENCE, 0, NOREG, NOREG, NOREG);
        return;
    case ATOM_LOAD:
        plain_addr(f->xargs[i->a], &a);
        emit_load(d, &a, mem);
        return;
    case ATOM_STORE:
        r = reg_of(f->xargs[i->a + 1]);
        plain_addr(f->xargs[i->a], &a);
        emit_store(r, &a, mem);
        if (!relaxed)
            emit(X_MFENCE, 0, NOREG, NOREG, NOREG);
        return;
    }
    move_to(RDI, f->xargs[i->a]);
    if (kind == ATOM_CAS) {
        move_to(RAX, f->xargs[i->a + 1]);
        move_to(RDX, f->xargs[i->a + 2]);
    } else {
        move_to(RSI, f->xargs[i->a + 1]);
    }
    m = emit(X_ATOMIC, 0, RAX, NOREG, NOREG);
    m->imm = code;
    m->pmask = kind == ATOM_CAS ? BIT(RDI) | BIT(RAX) | BIT(RDX) : BIT(RDI) | BIT(RSI);
    if (kind != ATOM_CAS)
        emit(X_DEFREG, 1, RSI, NOREG, NOREG);
    if (uses[v])
        emit(X_MOV, 1, d, RAX, NOREG);
}

static MIns *emit_vex(u32 enc, int form, u32 d, u32 s0, u32 s1, u32 s2, int imm8);
/* (as below, for sel_math) */
#define VE(opc, map, pp, w) ((u32)(opc) | (u32)(map) << 8 | (u32)(pp) << 10 | (u32)(w) << 12)
#define XF_FMA 17
int opt_x64_fma;
int opt_x64_xmm16; /* AVX-512 F, VL, BW and DQ (-march=native / x86-64-v4): xmm16-xmm31 hold the floating and vector values
                      that xmm0-xmm12 have no room for, where every instruction on them has an EVEX form (MCC_NOXMM16: off;
                      MCC_XMM16=2: such values go there first in every function, to test the encodings) */
int opt_x64_popcnt; /* POPCNT (-mpopcnt, -march=native / x86-64-v2): __builtin_popcount is the instruction (MCC_NOPOPCNT: the shifts and masks) */
int opt_x64_bmi2; /* BMI2 (-mbmi2, -march=native / x86-64-v3): shifts by a register count as shlx / shrx / sarx (MCC_NOSHLX: shl %cl) */
int opt_math_errno = 1; /* sqrt of a negative number sets errno (as the C library's does): not done in line; -fno-math-errno */

/* A call of one of the mathematical library's functions that one instruction does: in line. A function of that name
   defined in this file is the program's own and is called. */
static int sel_math(u32 v)
{
    static const struct { const char *name; u8 how; u8 sse41; u8 errno_; u32 op; u8 imm; } fns[] = {
        { "sqrt", 0, 0, 1, O_F2 | O_0F | 0x51, 0 },
        { "fabs", 1, 0, 0, 0, 0 },
        { "floor", 0, 1, 0, O_66 | O_0F | O_3A | 0x0b, 9 },   /* roundsd: down, no inexact */
        { "ceil", 0, 1, 0, O_66 | O_0F | O_3A | 0x0b, 10 },
        { "trunc", 0, 1, 0, O_66 | O_0F | O_3A | 0x0b, 11 },
        { "nearbyint", 0, 1, 0, O_66 | O_0F | O_3A | 0x0b, 12 }, /* the current rounding, no inexact */
        { "rint", 0, 1, 0, O_66 | O_0F | O_3A | 0x0b, 4 },
        { "lrint", 2, 0, 0, O_F2 | O_0F | 0x2d, 0 },          /* cvtsd2si: the current rounding */
        { "llrint", 2, 0, 0, O_F2 | O_0F | 0x2d, 0 },
        { 0, 0, 0, 0, 0, 0 }
    };
    Ins *i = &f->ins[v];
    const char *nm;
    u32 sym, x, k;
    size_t bl;
    int isf;
    MIns *m;
    if (f->ins[i->c].op != OP_ADDR || f->ins[i->c].b || i->b < 1 || i->b > 3 ||
        (i->flags & (IF_SRET | IF_ASM | IF_ATOMIC | IF_ALLOCA)))
        return 0;
    sym = f->ins[i->c].a;
    if (obj->syms[sym].sec != SEC_UNDEF && obj->syms[sym].sec != SEC_NONE)
        return 0;
    nm = intern_str(obj->syms[sym].name);
    x = f->xargs[i->a];
    bl = strlen(nm);
    isf = bl > 1 && nm[bl - 1] == 'f';
    if (f->ins[x].ty != (isf ? IT_F32 : IT_F64))
        return 0;
    if (i->b == 3) {
        /* fma (x, y, z), fmaf: with FMA (-mfma, -march=native / x86-64-v3) the instruction, x * y + z rounded once
           (it was a call: the C library's fma is that instruction behind a test of the processor, and the call
           spilled every live floating register around it). MCC_NOFMACALL: the call. */
        u32 y = f->xargs[i->a + 1], z = f->xargs[i->a + 2];
        static int off = -1;
        if (off < 0)
            off = getenv("MCC_NOFMACALL") != 0;
        if (off || !opt_x64_fma || strcmp(nm, isf ? "fmaf" : "fma") != 0 || i->ty != f->ins[x].ty ||
            f->ins[y].ty != i->ty || f->ins[z].ty != i->ty)
            return 0;
        emit_vex(VE(0xa9, 2, 1, !isf), XF_FMA, VREG0 + v, reg_of(x), reg_of(y), reg_of(z), -1);
        return 1;
    }
    if (i->b == 2) {
        /* ldexp (x, n), scalbn (x, n) with AVX-512: n made floating (any int is far past where the result is 0 or
           infinite before its conversion rounds), then vscalefss / vscalefsd, x * 2^n rounded once as the
           library's (clang does the same). MCC_NOLDEXP: the call. */
        u32 n = f->xargs[i->a + 1], t;
        static int off = -1;
        if (off < 0)
            off = getenv("MCC_NOLDEXP") != 0;
        if (off || !opt_x64_xmm16 || opt_math_errno || f->ins[n].ty != IT_I32 || i->ty != f->ins[x].ty ||
            (strcmp(nm, isf ? "ldexpf" : "ldexp") != 0 && strcmp(nm, isf ? "scalbnf" : "scalbn") != 0))
            return 0;
        t = new_vreg(1);
        m = emit(X_SITOF, !isf, t, reg_of(n), NOREG);
        m->cc = 0;
        /* EVEX.66.0F38 2D, W for double (the VE () fields; VE_Z says EVEX) */
        emit_vex(0x2du | 2u << 8 | 1u << 10 | (u32)!isf << 12 | 0x20000u, XF_RVM, VREG0 + v, reg_of(x), t, NOREG, -1);
        return 1;
    }
    for (k = 0; fns[k].name; k++)
        if (strlen(fns[k].name) == bl - (size_t)isf && strncmp(nm, fns[k].name, bl - (size_t)isf) == 0)
            break;
    if (!fns[k].name || (fns[k].sse41 && !opt_x64_sse41) || (fns[k].errno_ && opt_math_errno))
        return 0;
    if (fns[k].how == 2 ? i->ty != IT_I64 && i->ty != IT_I32 : i->ty != f->ins[x].ty)
        return 0;
    m = emit(X_FUN, fns[k].how == 2 ? i->ty == IT_I64 : !isf, VREG0 + v, reg_of(x), NOREG);
    m->cc = fns[k].how;
    m->imm = (i64)fns[k].op | (i64)fns[k].imm << 32;
    if (isf && fns[k].how != 1)
        m->imm = (m->imm & ~(i64)0xff00ff) | (fns[k].how == 0 && fns[k].sse41 ? (O_66 | 0x0a) : (O_F3 | (fns[k].op & 0xff)));
    m->sym = isf; /* the argument is single precision */
    return 1;
}

static void sel_call(u32 v)
{
    Ins *i = &f->ins[v];
    u32 n = i->b, nfixed = f->xargs[i->a - 1], k, stack, nfr = 0;
    u64 pmask = 0;
    MIns *m;
    Addr a;
    u32 callee = NOREG;
    int sret_regs = (i->flags & IF_SRET) && i->mem, ymm = i->ty == IT_V256 || i->ty == IT_V512;

    if (i->flags & IF_ASM) {
        sel_asm(v);
        return;
    }
    if (f->ins[i->c].op == OP_ADDR && obj->syms[f->ins[i->c].a].isdev) {
        m = emit(X_MOVI, 0, VREG0 + v, NOREG, NOREG); /* CUDA: this is not device code */
        m->imm = 0;
        return;
    }
    if (i->flags & IF_ATOMIC) {
        sel_atomic(v);
        return;
    }
    if (sel_math(v))
        return;
    if (i->flags & IF_ALLOCA) {
        k = (u32)f->ins[i->c].a; /* 0: take stack, 1: the stack pointer, 2: set it */
        m = k == 2 ? emit(X_ALLOCA, 1, NOREG, reg_of(f->xargs[i->a]), NOREG)
            : emit(X_ALLOCA, 1, VREG0 + v, k == 1 ? NOREG : reg_of(f->xargs[i->a]), NOREG);
        m->imm = k;
        uses_fp = uses_alloca = 1;
        return;
    }
    args_reserve(n + 1);
    for (k = 0; k < n; k++) {
        Ins *ai = &f->ins[f->xargs[i->a + k]];
        if (k == 0 && sret_regs) {
            a_kind[k] = AK_SKIP;
        } else if (ai->op == OP_BYVAL) {
            a_kind[k] = AK_BLK;
            a_size[k] = ai->b | (ai->c > 8 ? 0x80000000U : 0);
        } else {
            a_kind[k] = is_xmm(ai->ty) ? AK_FP : AK_INT;
            ymm |= ai->ty == IT_V256 || ai->ty == IT_V512;
        }
    }
    stack = abi_assign(n, &nfr);
    if (stack > outargs)
        outargs = stack;
    if (f->ins[i->c].op != OP_ADDR || f->ins[i->c].b != 0)
        callee = reg_of(i->c);
    /* blocks first: a long one is copied by a call */
    for (k = 0; k < n; k++) {
        if (a_kind[k] == AK_BLK) {
            Ins *ai = &f->ins[f->xargs[i->a + k]];
            u32 off = a_loc[k] & ~LOC_STACK, src = reg_of(f->xargs[i->a + k]);
            if (ai->b > 128) {
                u32 t = new_vreg(0);
                m = emit(X_ADDI, 1, t, RSP, NOREG);
                m->imm = off;
                runtime_call(runtime_sym("memcpy", &sym_memcpy), t, 0, src, 0, 1, ai->b);
                /* the registers of this call's own arguments were not disturbed: none is set yet */
            } else {
                Addr s;
                reg_addr(&a, RSP, off);
                reg_addr(&s, src, 0);
                block_move(&a, &s, ai->b);
            }
        }
    }
    for (k = 0; k < n; k++) {
        if (a_kind[k] != AK_BLK && a_loc[k] != LOC_NONE && (a_loc[k] & LOC_STACK)) {
            int ty = f->ins[f->xargs[i->a + k]].ty;
            reg_addr(&a, RSP, a_loc[k] & ~LOC_STACK);
            emit_store(reg_of(f->xargs[i->a + k]), &a, is_xmm(ty) ? ty_mem(ty) : M_64);
        }
    }
    for (k = 0; k < n; k++) {
        if (a_loc[k] != LOC_NONE && !(a_loc[k] & LOC_STACK)) {
            move_to(a_loc[k], f->xargs[i->a + k]);
            pmask |= BIT(a_loc[k]);
        }
    }
    if (callee == NOREG && obj->syms[f->ins[i->c].a].trap) {
        /* a function declared with the error attribute: the call was to be
           optimised away, and what could not be proved dead traps */
        emit(X_UD2, 0, NOREG, NOREG, NOREG);
        return;
    }
    if (nfixed != 0xffffffffU) {
        /* a function that takes any arguments wants to know how many are in xmm registers */
        m = emit(X_MOVI, 0, RAX, NOREG, NOREG);
        m->imm = nfr;
        pmask |= BIT(RAX);
    }
    if (callee == NOREG) {
        m = emit(X_CALL, 0, NOREG, NOREG, NOREG);
        m->sym = f->ins[i->c].a;
    } else {
        m = emit(X_CALLR, 0, NOREG, callee, NOREG);
    }
    m->flags = MF_CALL;
    m->pmask = pmask;
    m->cc = (u8)ymm; /* 256-bit arguments or result: no vzeroupper before it */
    has_calls = 1;
    if (sret_regs) {
        /* a small record comes back in two registers, each rax/rdx or xmm0/xmm1 by its class; the place for it holds 16 bytes */
        u32 r0 = i->flags & IF_SSE0 ? XMM0 : RAX;
        u32 r1 = i->flags & IF_SSE1 ? (i->flags & IF_SSE0 ? XMM0 + 1 : XMM0) : (i->flags & IF_SSE0 ? RAX : RDX);
        plain_addr(f->xargs[i->a], &a);
        emit_store(r0, &a, r0 >= XMM0 ? M_F64 : M_64);
        if (i->mem > 8) {
            a.off += 8;
            emit_store(r1, &a, r1 >= XMM0 ? M_F64 : M_64);
        }
    }
    if (i->ty != IT_VOID && uses[v])
        emit(X_MOV, 1, VREG0 + v, is_xmm(i->ty) ? XMM0 : RAX, NOREG);
}

/* ---- vectors: AVX / AVX2 / F16C / BMI2 ----
   A vector value is one register, xmm or ymm by its type (IT_V128, IT_V256); lane operations carry the
   lane kind in Ins.mem. Everything is written with VEX encodings (the upper half of a ymm register is
   cleared or kept as the instruction says, never by a legacy SSE instruction in between). */

#define VE(opc, map, pp, w) ((u32)(opc) | (u32)(map) << 8 | (u32)(pp) << 10 | (u32)(w) << 12)
#define VE_L 0x2000u
#define VE_Z 0x20000u /* 512 bits (EVEX) */
#define VE_DIGIT(d) ((u32)(d) << 14)

static int lane_bits(int mem)
{
    switch (mem) {
    case M_8S:
    case M_8U:
        return 8;
    case M_16S:
    case M_16U:
        return 16;
    case M_32:
    case M_F32:
        return 32;
    }
    return 64;
}

/* The VEX instruction (L clear) for lane operation op on lanes of kind mem, or 0 if there is none. */
static u32 vec_op_enc(int op, int mem)
{
    int b = lane_bits(mem), fl = mem == M_F32 || mem == M_F64, pd = mem == M_F64;
    switch (op) {
    case OP_FADD: return VE(0x58, 1, pd, 0);
    case OP_FSUB: return VE(0x5c, 1, pd, 0);
    case OP_FMUL: return VE(0x59, 1, pd, 0);
    case OP_FDIV: return VE(0x5e, 1, pd, 0);
    case OP_ADD: return fl ? 0 : VE(b == 8 ? 0xfc : b == 16 ? 0xfd : b == 32 ? 0xfe : 0xd4, 1, 1, 0);
    case OP_SUB: return fl ? 0 : VE(b == 8 ? 0xf8 : b == 16 ? 0xf9 : b == 32 ? 0xfa : 0xfb, 1, 1, 0);
    case OP_MUL: return fl ? 0 : b == 16 ? VE(0xd5, 1, 1, 0) : b == 32 ? VE(0x40, 2, 1, 0) : 0;
    case OP_AND: return VE(0xdb, 1, 1, 0);
    case OP_OR: return VE(0xeb, 1, 1, 0);
    case OP_XOR: return VE(0xef, 1, 1, 0);
    case OP_VSMAX:
        return fl ? VE(0x5f, 1, pd, 0) : b == 8 ? VE(0x3c, 2, 1, 0) : b == 16 ? VE(0xee, 1, 1, 0) : b == 32 ? VE(0x3d, 2, 1, 0) : 0;
    case OP_VSMIN:
        return fl ? VE(0x5d, 1, pd, 0) : b == 8 ? VE(0x38, 2, 1, 0) : b == 16 ? VE(0xea, 1, 1, 0) : b == 32 ? VE(0x39, 2, 1, 0) : 0;
    case OP_VUMAX:
        return fl ? 0 : b == 8 ? VE(0xde, 1, 1, 0) : b == 16 ? VE(0x3e, 2, 1, 0) : b == 32 ? VE(0x3f, 2, 1, 0) : 0;
    case OP_VUMIN:
        return fl ? 0 : b == 8 ? VE(0xda, 1, 1, 0) : b == 16 ? VE(0x3a, 2, 1, 0) : b == 32 ? VE(0x3b, 2, 1, 0) : 0;
    }
    return 0;
}

/* the lane kind of the 512-bit operation being selected (-1: the encodings say W themselves) */
static int zlane = -1;

/* EVEX wants W set for the 64-bit-lane forms that VEX writes without it (vpaddq, vaddpd, vpsllq, vpbroadcastq ...);
   the bitwise operations are the same bits as their 32-bit forms */
static u32 evex_w(u32 enc)
{
    u32 op = XE_OPC(enc);
    if (!(enc & VE_Z) || zlane < 0 || (zlane != M_64 && zlane != M_F64))
        return enc;
    if (XE_MAP(enc) == 1 && XE_PP(enc) == 1 && (op == 0xdb || op == 0xdf || op == 0xeb || op == 0xef))
        return enc;
    return enc | 0x1000u;
}

/* d = instruction enc in form (XF_*) on s0 s1 s2; imm8 < 0: no immediate byte */
static MIns *emit_vex(u32 enc, int form, u32 d, u32 s0, u32 s1, u32 s2, int imm8)
{
    MIns *m;
    enc = evex_w(enc);
    m = emit(X_VEX, form, d, s0, s1);
    m->s2 = s2;
    m->imm = (i64)((u64)enc | (imm8 >= 0 ? (u64)1 << 32 | (u64)(u8)imm8 << 40 : 0));
    return m;
}

/* the internal form of a test: reg = s0, rm = s1, nothing written but the flags */
#define XF_TEST 16
/* ... and of -ffp-contract's vfmadd: d = s0 * s1 + s2 by a 213 encoding; the product commutes, so the 231 form (d the
   addend) or either factor in d's place saves the move */
#define XF_FMA 17
/* ... and of an FMA intrinsic, d = s0 * s1 + s2 with s0 always in vvvv: of several NaN operands the processor returns
   the factor in vvvv, then the other factor, then the addend, so s0 there gives _mm256_fmadd_ps(a, b, c) the NaN
   clang's code gives, whichever encoding the registers choose (231 with d the addend: a loop's accumulator) */
#define XF_FMAI 18

/* May the r/m operand of VEX instruction enc be memory? Not for the mask moves (the memory form is no instruction) nor
   for vmovhlps / vmovlhps (whose memory forms are other instructions). */
static int rm_mem_ok(u32 enc)
{
    u32 op = XE_OPC(enc);
    if (XE_MAP(enc) == 2 && op == 0x2d && XE_Z(enc))
        return 0; /* vscalefss / vscalefsd as sel_math writes them: the displacement would be scaled as a vector's */
    if (XE_MAP(enc) != 1)
        return 1;
    return op != 0x50 && op != 0xd7 && op != 0x12 && op != 0x16 && op != 0xc5 && op != 0xf7;
}

static int xt_is_vec(int xt)
{
    return xt >= XT_M512 && xt <= XT_M128I;
}

/* The operand of vector instruction u that its encoding can take from memory (its r/m), or 0. */
static u32 vec_mem_operand(u32 u)
{
    Ins *x = &f->ins[u];
    if (x->op == OP_XI) {
        const X86I *t = &x86i_tab[x->c];
        u32 r[3], n = 0, k;
        if (t->kind != XK_VEX || !xt_is_vec(t->ret) || !rm_mem_ok(t->enc))
            return 0;
        for (k = 0; k < x->b && k < 5; k++)
            if (t->arg[k] != XT_IMM) {
                if (n == 3)
                    return 0;
                r[n++] = f->xargs[x->a + k];
            }
        if (t->form == XF_RVM && n == 2 && r[0] != r[1])
            return r[1];
        if (t->form == XF_RVMS && n == 2 && r[0] != r[1])
            return r[0];
        if (t->form == XF_RM && n == 1)
            return r[0];
        return 0;
    }
    if (fused[u] == FUSE_FMA || (fma_sum && fma_sum[u]))
        return 0; /* (in a vfmadd: its operands are registers) */
    if (is_vec(x->ty) && ir_opcount(f, u) == 2 && vec_op_enc(x->op, x->mem) && x->a != x->b)
        return x->b;
    return 0;
}

static int refers(u32 u, u32 v)
{
    u32 n = ir_opcount(f, u), k;
    for (k = 0; k < n; k++)
        if (*ir_opref(f, u, k) == v)
            return 1;
    return 0;
}

/* d = instruction enc on register s0 (vvvv; NOREG: none) and, as its r/m, the memory the fused load ld reads */
static void emit_vex_load(u32 enc, u32 d, u32 s0, u32 ld, int imm8)
{
    Addr a;
    MIns *m;
    enc = evex_w(enc); /* (as emit_vex: vaddpd zmm, zmm, [mem] without W is no instruction) */
    addr_of(f->ins[ld].a, &a);
    m = emit(X_VEXM, (s0 != NOREG ? 4 : 0) | (imm8 >= 0 ? 2 : 0), d, s0, a.base);
    m->s2 = a.idx;
    m->sym = a.sym;
    m->flags = a.flags;
    if (!fits32(a.off))
        die("%s: address offset out of range", f->name);
    m->imm = (i64)((u64)enc << 32 | (u32)a.off);
    m->cc = (u8)(imm8 >= 0 ? imm8 : 0);
}

/* d (or, with st, the memory from s0) = instruction enc with the memory operand a; s0 as vvvv when not st */
static void emit_vexm(u32 enc, int st, u32 d, u32 s0, Addr *a, int imm8)
{
    MIns *m;
    enc = evex_w(enc);
    m = emit(X_VEXM, (st ? 1 : s0 != NOREG ? 4 : 0) | (imm8 >= 0 ? 2 : 0), st ? NOREG : d, s0, a->base);
    m->s2 = a->idx;
    m->sym = a->sym;
    m->flags = a->flags;
    if (!fits32(a->off))
        die("%s: address offset out of range", f->name);
    m->imm = (i64)((u64)enc << 32 | (u32)a->off);
    m->cc = (u8)(imm8 >= 0 ? imm8 : 0);
}

/* a new vector register of 16 or 32 bytes */
static u32 vtmp_w(int wide)
{
    return new_vreg(cls_of(wide ? IT_V256 : IT_V128));
}

static u32 const_sym(const u8 *p, u32 n);

/* a new register with the n bytes at p repeated over 16 or 32 bytes (n = 1, 2, 4, 8, 16 or 32) */
static u32 vconst_w(int wide, const u8 *p, u32 n)
{
    u8 b[32];
    u32 k, t = vtmp_w(wide), w = wide ? 32 : 16;
    Addr a;
    for (k = 0; k < w; k++)
        b[k] = p[k % n];
    memset(&a, 0, sizeof a);
    a.base = a.idx = NOREG;
    a.sym = const_sym(b, w);
    a.flags = XF_SYM;
    emit_vexm(0x110 | (wide ? VE_L : 0), 0, t, NOREG, &a, -1); /* vmovups */
    return t;
}

static u32 vsplat_w(int wide, u64 val, int bytes)
{
    u8 b[8];
    int k;
    for (k = 0; k < 8; k++)
        b[k] = (u8)(val >> (8 * k));
    return vconst_w(wide, b, (u32)bytes);
}

/* the address of OP_VLOAD / OP_VSTORE v: a + b, or a + c for a store */
static void vaddr(u32 v, Addr *a)
{
    Ins *i = &f->ins[v];
    u32 off = i->op == OP_VLOAD ? i->b : i->c, base = reg_of(i->a);
    i64 c;
    if (const_of(off, &c) && fits32(c)) {
        reg_addr(a, base, c);
    } else {
        reg_addr(a, base, 0);
        a->idx = reg_of(off);
    }
}

static void sel_xi(u32 v);
static void sel_avx_more(u32 v);

/* Does sel_avx (VEX) make v? Intrinsics, 256-bit values and whole-vector loads and stores always; in a function compiled
   for AVX also the 128-bit operations it knows. The rest of the 128-bit work is sel_vec's (SSE2 / SSE4.1). */
static int avx_takes(u32 v)
{
    Ins *i = &f->ins[v];
    int op = i->op;
    if (op == OP_XI || ((op == OP_LOAD || op == OP_STORE) && i->mem >= M_V128))
        return 1;
    if (op == OP_PARAM || op == OP_CALL)
        return 0;
    if (op == OP_SELECT)
        return fn_avx && is_vec(i->ty) && is_vec(f->ins[i->a].ty);
    if (i->ty == IT_V256 || i->ty == IT_V512)
        return 1;
    if (i->ty != IT_V128 && op != OP_VSTORE && op != OP_VSUM)
        return 0;
    if (!fn_avx)
        return 0;
    switch (op) {
    case OP_CONST:
    case OP_VSPLAT:
    case OP_NEG:
    case OP_FNEG:
    case OP_NOT:
        return 1;
    case OP_VLOAD:
    case OP_VSTORE:
    case OP_VSUM:
    case OP_VIOTA:
    case OP_VGATHER:
    case OP_VMATH:
    case OP_SITOF:
    case OP_FTOSI:
    case OP_FEXT:
    case OP_FTRUNC:
    case OP_FEQ: case OP_FNE: case OP_FLT: case OP_FLE: case OP_FGT: case OP_FGE:
        return 1;
    case OP_SHL:
    case OP_SHR:
    case OP_SAR:
        return lane_bits(i->mem) != 8 && !(op == OP_SAR && lane_bits(i->mem) == 64) &&
               !(lane_bits(i->mem) == 16 && !is_floating(i->b) && f->ins[i->b].ty == IT_V128);
    default:
        return vec_op_enc(op, i->mem) != 0 || (op >= OP_EQ && op <= OP_UGE);
    }
}

static void sel_avx(u32 v)
{
    Ins *i = &f->ins[v];
    u32 d = VREG0 + v, L = i->ty == IT_V512 ? VE_Z : i->ty == IT_V256 ? VE_L : 0, enc, t;
    int wc = i->ty == IT_V512 ? 2 : i->ty == IT_V256; /* 0 xmm, 1 ymm, 2 zmm */
    int op = i->op, b;
    i64 c;
    MIns *m;
    Addr a;

    zlane = i->ty == IT_V512 ? i->mem : -1;

    switch (op) {
    case OP_XI:
        sel_xi(v);
        return;
    case OP_LOAD:
        if (fused[v] == FUSE_LOAD)
            return; /* the memory operand of its user */
        addr_of(i->a, &a);
        emit_load(d, &a, i->mem);
        return;
    case OP_STORE: {
        u32 val = reg_of(i->b);
        addr_of(i->a, &a);
        emit_store(val, &a, i->mem);
        return;
    }
    case OP_VLOAD:
    case OP_VSTORE:
        if (i->flags & 0x80) {
            sel_avx_more(v);
            return;
        }
        {
        /* (opt_vec.c's: the address is a + b, or a + c for a store) */
        u32 off = op == OP_VLOAD ? i->b : i->c, base = reg_of(i->a);
        int mem = (op == OP_VLOAD ? i->ty : f->ins[i->b].ty) == IT_V256 ? M_V256 : M_V128;
        if (const_of(off, &c) && fits32(c)) {
            reg_addr(&a, base, c);
        } else {
            reg_addr(&a, base, 0);
            a.idx = reg_of(off);
        }
        if (op == OP_VLOAD)
            emit_load(d, &a, mem);
        else
            emit_store(reg_of(i->b), &a, mem);
        return;
    }
    case OP_CONST:
        materialise(v, d);
        return;
    case OP_VSPLAT: {
        int lane = i->mem, sty = f->ins[i->a].ty;
        if (is_const_splat(v)) {
            /* a broadcast from read-only data, where the splat is (out of loops): kept in a register, or, if ra spills
               it, one load per use */
            sel_splat_const(v, d);
            return;
        }
        if (fused[i->a] == FUSE_LOAD) {
            /* the scalar straight from memory: vbroadcastss / vpbroadcastq / vbroadcastsd m, not a load and a splat */
            int bits = mem_bytes[f->ins[i->a].mem] * 8;
            enc = bits == 32 ? 0x618 : 0xd12; /* (xmm: vmovddup m64) */
            if (i->ty == IT_V256)
                enc = bits == 32 ? 0x2618 : 0x2619;
            if (i->ty == IT_V512)
                enc = (bits == 32 ? 0x618 : 0x1619) | VE_Z;
            emit_vex_load(enc, d, NOREG, i->a, -1);
            return;
        }
        if (sty == IT_F32)
            lane = M_F32;
        else if (sty == IT_F64)
            lane = M_F64;
        else if (sty == IT_I64 && lane_bits(lane) < 64)
            lane = M_64;
        m = emit(X_YSPLAT, wc, d, reg_of(i->a), NOREG);
        m->cc = (u8)lane;
        return;
    }
    case OP_SHL:
    case OP_SHR:
    case OP_SAR:
        b = lane_bits(i->mem);
        if (b == 8 || (op == OP_SAR && b == 64))
            die("%s: no x86-64 instruction shifts %d-bit lanes this way", f->name, b);
        if (const_of(i->b, &c)) {
            if (c >= b) {
                if (op != OP_SAR) {
                    emit(X_YZERO, 0, d, NOREG, NOREG);
                    return;
                }
                c = b - 1;
            }
            emit_vex(VE(b == 16 ? 0x71 : b == 32 ? 0x72 : 0x73, 1, 1, 0) | L | VE_DIGIT(op == OP_SHL ? 6 : op == OP_SHR ? 2 : 4), XF_VMI,
                     d, reg_of(i->a), NOREG, NOREG, (int)c);
        } else if (is_vec(f->ins[i->b].ty)) {
            if (b == 16)
                die("%s: no x86-64 instruction shifts 16-bit lanes by lanes", f->name);
            {
                u32 sq29_ = reg_of(i->b);
                u32 sq30_ = reg_of(i->a);
                emit_vex(VE(op == OP_SHL ? 0x47 : op == OP_SHR ? 0x45 : 0x46, 2, 1, b == 64) | L, XF_RVM, d, sq30_, sq29_, NOREG, -1);
            }
        } else {
            t = new_vreg(1 | VC_V128);
            emit_vex(VE(0x6e, 1, 1, f->ins[i->b].ty == IT_I64), XF_RM, t, reg_of(i->b), NOREG, NOREG, -1); /* vmovd */
            enc = op == OP_SHL ? 0xf0 : op == OP_SHR ? 0xd0 : 0xe0;
            emit_vex(VE(enc + (b == 16 ? 1 : b == 32 ? 2 : 3), 1, 1, 0) | L, XF_RVM, d, reg_of(i->a), t, NOREG, -1);
        }
        return;
    case OP_NEG:
    case OP_FNEG:
    case OP_NOT:
        t = new_vreg(cls_of(i->ty));
        if (op == OP_NOT) {
            emit(X_YONES, wc, t, NOREG, NOREG);
            emit_vex(VE(0xef, 1, 1, 0) | L, XF_RVM, d, reg_of(i->a), t, NOREG, -1);
        } else if (op == OP_FNEG || i->mem == M_F32 || i->mem == M_F64) {
            m = emit(X_YSIGN, wc, t, NOREG, NOREG);
            m->cc = i->mem == M_F64 ? M_F64 : M_F32;
            emit_vex(VE(0xef, 1, 1, 0) | L, XF_RVM, d, reg_of(i->a), t, NOREG, -1);
        } else {
            emit(X_YZERO, 0, t, NOREG, NOREG);
            emit_vex(vec_op_enc(OP_SUB, i->mem) | L, XF_RVM, d, t, reg_of(i->a), NOREG, -1);
        }
        return;
    case OP_VSUM:
    case OP_VIOTA:
    case OP_VGATHER:
    case OP_VMATH:
    case OP_SITOF:
    case OP_FTOSI:
    case OP_FEXT:
    case OP_FTRUNC:
    case OP_SELECT:
        sel_avx_more(v);
        return;
    case OP_FMUL:
        if (fused[v] == FUSE_FMA)
            return; /* in its user's vfmadd */
        goto binop;
    case OP_FADD:
    case OP_FSUB:
        if (fused[i->a] == FUSE_FMA || fused[i->b] == FUSE_FMA) { /* (-ffp-contract) as the scalar a * b + c: one rounding */
            int left = fused[i->a] == FUSE_FMA;
            Ins *p = &f->ins[left ? i->a : i->b];
            u32 c2 = left ? i->b : i->a;
            /* (packed: vfmadd213ps / pd a8, vfmsub213 aa, vfnmadd213 ac; the scalar forms are one above) */
            {
                u32 sq31_ = reg_of(c2);
                u32 sq32_ = reg_of(p->b);
                u32 sq33_ = reg_of(p->a);
                emit_vex(VE(op == OP_FADD ? 0xa8 : left ? 0xaa : 0xac, 2, 1, i->mem == M_F64) | L, XF_FMA, d, sq33_, sq32_, sq31_, -1);
            }
            return;
        }
        goto binop;
    default:
    binop:
        enc = vec_op_enc(op, i->mem);
        if (!enc) {
            if ((op >= OP_EQ && op <= OP_UGE) || (op >= OP_FEQ && op <= OP_FGE)) {
                sel_avx_more(v);
                return;
            }
            break;
        }
        if (fused[i->b] == FUSE_LOAD)
            emit_vex_load(enc | L, d, reg_of(i->a), i->b, -1);
        else
            {
                u32 sq34_ = reg_of(i->b);
                u32 sq35_ = reg_of(i->a);
                emit_vex(enc | L, XF_RVM, d, sq35_, sq34_, NOREG, -1);
            }
        return;
    }
    die("internal: x86-64 vector operation %d (lanes %d) in %s", op, i->mem, f->name);
}

/* d = the constant splat v, broadcast from read-only data */
static void sel_splat_const(u32 v, u32 d)
{
    Ins *i = &f->ins[v], *c = &f->ins[i->a];
    int sty = c->ty, bits = sty == IT_F32 ? 32 : sty == IT_F64 ? 64 : lane_bits(i->mem);
    u64 val = (u64)c->a | ((u64)c->b << 32);
    u8 b[8];
    u32 k, enc;
    MIns *m;
    if (sty == IT_I64 && bits < 64)
        bits = 64;
    for (k = 0; k < 8; k++)
        b[k] = (u8)(val >> (8 * k));
    enc = (bits == 8 ? 0x678 : bits == 16 ? 0x679 : bits == 32 ? 0x618 : 0x659) | (i->ty == IT_V256 ? 0x2000u : 0);
    if (bits == 64 && i->ty == IT_V256)
        enc = 0x2619; /* vbroadcastsd */
    if (i->ty == IT_V512)
        enc = (bits == 8 ? 0x678 : bits == 16 ? 0x679 : bits == 32 ? 0x618 : 0x1619) | VE_Z; /* (EVEX: vbroadcastsd is W1) */
    m = emit(X_VEXM, 0, d, NOREG, NOREG);
    m->s2 = NOREG;
    m->sym = const_sym(b, (u32)bits / 8);
    m->flags = XF_SYM;
    m->imm = (i64)((u64)enc << 32);
}

/* sel_avx for what opt_vec.c makes besides lane arithmetic: sums across lanes, lane numbers, sqrt / rounding, conversions,
   bitwise selects, comparisons, widening loads and narrowing stores; 128 or 256 bits, VEX encoded. The results are those of
   sel_vec's SSE code for the same operations. */
static void sel_avx_more(u32 v)
{
    Ins *i = &f->ins[v];
    u32 d = VREG0 + v, L = i->ty == IT_V256 ? VE_L : 0, t, u, ra, rb;
    int op = i->op, k = i->mem, n = lane_bits(k) / 8, pd = k == M_F64, wide = i->ty == IT_V256;
    MIns *m;
    Addr a;

    switch (op) {
    case OP_VLOAD: {
        int nk = i->flags & 0x7f, byte = nk == M_8S || nk == M_8U, sgn = nk == M_8S || nk == M_16S;
        vaddr(v, &a);
        emit_vexm(VE(byte ? (sgn ? 0x21 : 0x31) : (sgn ? 0x23 : 0x33), 2, 1, 0) | L, 0, d, NOREG, &a, -1); /* vpmov[sz]x b/w d */
        return;
    }
    case OP_VSTORE: {
        /* each lane's low bits, sign-extended so that the saturating packs keep them as they are */
        int nk = i->flags & 0x7f, byte = nk == M_8S || nk == M_8U;
        u32 x = reg_of(i->b);
        wide = f->ins[i->b].ty == IT_V256;
        L = wide ? VE_L : 0;
        t = vtmp_w(wide);
        emit_vex(VE(0x72, 1, 1, 0) | L | VE_DIGIT(6), XF_VMI, t, x, NOREG, NOREG, byte ? 24 : 16); /* vpslld */
        u = vtmp_w(wide);
        emit_vex(VE(0x72, 1, 1, 0) | L | VE_DIGIT(4), XF_VMI, u, t, NOREG, NOREG, byte ? 24 : 16); /* vpsrad */
        t = vtmp_w(wide);
        emit_vex(VE(0x6b, 1, 1, 0) | L, XF_RVM, t, u, u, NOREG, -1); /* vpackssdw */
        if (wide) {
            u = vtmp_w(1);
            emit_vex(VE(0x00, 3, 1, 1) | VE_L, XF_RM, u, t, NOREG, NOREG, 0x08); /* vpermq: the two halves' words together */
            t = u;
        }
        if (byte) {
            u = vtmp_w(0);
            emit_vex(VE(0x63, 1, 1, 0), XF_RVM, u, t, t, NOREG, -1); /* vpacksswb */
            t = u;
        }
        vaddr(v, &a);
        emit_vexm(wide ? (byte ? VE(0xd6, 1, 1, 0) : VE(0x7f, 1, 2, 0)) : byte ? VE(0x7e, 1, 1, 0) : VE(0xd6, 1, 1, 0), 1, NOREG, t,
                  &a, -1); /* vmovq / vmovdqu / vmovd */
        return;
    }
    case OP_VSUM: {
        u32 x = reg_of(i->a), lo, hi;
        int fl = (int)i->flags, ak = k, fsum = (ak == M_F32 || ak == M_F64);
        if (f->ins[i->a].ty == IT_V256) {
            hi = new_vreg(1 | VC_V128);
            emit_vex(VE(0x39, 3, 1, 0) | VE_L, XF_MR, hi, x, NOREG, NOREG, 1); /* vextracti128 */
            lo = new_vreg(1 | VC_V128);
            emit(X_YMOVLO, 0, lo, x, NOREG);
            if ((fl == 0 && !fsum) || fl == 5 || fl == 6) {
                /* each half summed (in its wider total), then the two added */
                u32 s1 = new_vreg(cls_of(i->ty)), s2 = new_vreg(cls_of(i->ty));
                m = emit(X_VSUM, 0, s1, lo, NOREG);
                m->cc = (u8)ak;
                m->imm = fl;
                m = emit(X_VSUM, 0, s2, hi, NOREG);
                m->cc = (u8)ak;
                m->imm = fl;
                emit(X_ADD, is_w(i->ty), d, s1, s2);
                return;
            }
            {
                static const u8 across[5] = {0, 0x3d, 0x39, 0x3f, 0x3b}; /* vpmaxsd vpminsd vpmaxud vpminud */
                u32 c = new_vreg(1 | VC_V128);
                u32 enc = !fl ? VE(0x58, 1, ak == M_F64, 0)                          /* vaddps / pd */
                          : fl >= 7 ? VE(fl == 7 ? 0xeb : fl == 8 ? 0xdb : 0xef, 1, 1, 0) /* vpor / vpand / vpxor */
                          : fsum ? VE(fl == 1 ? 0x5f : 0x5d, 1, ak == M_F64, 0) /* vmaxps / vminps (pd) */
                                 : VE(across[fl], 2, 1, 0);
                emit_vex(enc, XF_RVM, c, lo, hi, NOREG, -1);
                x = c;
            }
        } else {
            /* sel_vec's SSE code does the rest, on a register it may keep (it has no spill slots) */
            t = new_vreg(1 | VC_V128);
            emit(X_MOV, 1, t, x, NOREG);
            x = t;
        }
        m = emit(X_VSUM, 0, d, x, NOREG);
        m->cc = (u8)ak;
        m->imm = fl;
        return;
    }
    case OP_VIOTA: {
        u8 b[32];
        u64 st = (u64)(i64)(i32)i->a;
        u32 j, w = wide ? 32 : 16, nl = w / (u32)n;
        for (j = 0; j < nl; j++) {
            u64 x = st * j;
            int q;
            for (q = 0; q < n; q++)
                b[j * (u32)n + (u32)q] = (u8)(x >> (8 * q));
        }
        t = vconst_w(wide, b, w);
        emit(X_MOV, 1, d, t, NOREG);
        return;
    }
    case OP_VGATHER: {
        /* vpgatherdd / vgatherdps, every lane (AVX2: opt_vec.c makes these only then); an element narrower than four
           bytes is read as the four bytes there (opt_vec.c's range check keeps the reads inside the object: at most 3
           bytes past an element it reads anyway) and cut to its width */
        int ek = i->flags, sc = (int)i->c, eb = lane_bits(ek);
        u32 idx = reg_of(i->b), g = eb == 32 ? d : vtmp_w(wide);
        if (sc > 3) {
            u32 t2 = vtmp_w(wide);
            emit_vex(VE(0x72, 1, 1, 0) | L | VE_DIGIT(6), XF_VMI, t2, idx, NOREG, NOREG, sc); /* vpslld */
            idx = t2;
            sc = 0;
        }
        m = emit(X_GATHER, 0, g, NOREG, reg_of(i->a));
        m->s2 = idx;
        m->flags |= MF_NOTS1; /* (the result apart from the index) */
        m->cc = (u8)(1 << sc);
        m->imm = (i64)(VE(ek == M_F32 ? 0x92 : 0x90, 2, 1, 0) | L);
        if (eb == 32)
            return;
        if (ek == M_8U || ek == M_16U) {
            emit_vex(VE(0xdb, 1, 1, 0) | L, XF_RVM, d, g, vsplat_w(wide, eb == 8 ? 0xff : 0xffff, 4), NOREG, -1); /* vpand */
        } else {
            t = vtmp_w(wide);
            emit_vex(VE(0x72, 1, 1, 0) | L | VE_DIGIT(6), XF_VMI, t, g, NOREG, NOREG, 32 - eb); /* vpslld */
            emit_vex(VE(0x72, 1, 1, 0) | L | VE_DIGIT(4), XF_VMI, d, t, NOREG, NOREG, 32 - eb); /* vpsrad */
        }
        return;
    }
    case OP_VMATH: {
        static const u8 rnd[6] = {0, 9, 10, 11, 4, 12};
        if (i->b == VM_SQRT)
            emit_vex(VE(0x51, 1, pd, 0) | L, XF_RM, d, reg_of(i->a), NOREG, NOREG, -1); /* vsqrtps / pd */
        else
            emit_vex(VE(pd ? 0x09 : 0x08, 3, 1, 0) | L, XF_RM, d, reg_of(i->a), NOREG, NOREG, rnd[i->b]); /* vroundps / pd */
        return;
    }
    case OP_SITOF:
    case OP_FTOSI:
        if (op == OP_SITOF && i->mem == M_F64) {
            /* (opt_vec.c's doubles in four-byte lanes: the ints of an xmm to the doubles of a ymm) */
            emit_vex(VE(0xe6, 1, 2, 0) | L, XF_RM, d, reg_of(i->a), NOREG, NOREG, -1); /* vcvtdq2pd */
            return;
        }
        emit_vex(VE(0x5b, 1, op == OP_SITOF ? 0 : 2, 0) | L, XF_RM, d, reg_of(i->a), NOREG, NOREG, -1); /* vcvtdq2ps, vcvttps2dq */
        return;
    case OP_FEXT: /* the floats of an xmm to the doubles of a ymm (opt_vec.c's dbl) */
        emit_vex(VE(0x5a, 1, 0, 0) | L, XF_RM, d, reg_of(i->a), NOREG, NOREG, -1); /* vcvtps2pd */
        return;
    case OP_FTRUNC: /* the doubles of a ymm to the floats of an xmm: the length is the source's (EVEX: W1) */
        emit_vex(VE(0x5a, 1, 1, 1) | (f->ins[i->a].ty == IT_V256 ? VE_L : 0), XF_RM, d, reg_of(i->a), NOREG, NOREG, -1); /* vcvtpd2ps */
        return;
    case OP_SELECT: {
        u32 c = reg_of(i->a);
        if (i->ty != IT_V512) {
            /* the mask is whole lanes (a comparison's): vpblendvb, whatever their width */
            {
                u32 sq36_ = reg_of(i->b);
                u32 sq37_ = reg_of(i->c);
                emit_vex(VE(0x4c, 3, 1, 0) | L, XF_RVMR, d, sq37_, sq36_, c, -1);
            }
            return;
        }
        t = vtmp_w(wide);
        emit_vex(VE(0xdb, 1, 1, 0) | L, XF_RVM, t, c, reg_of(i->b), NOREG, -1); /* vpand */
        u = vtmp_w(wide);
        emit_vex(VE(0xdf, 1, 1, 0) | L, XF_RVM, u, c, reg_of(i->c), NOREG, -1); /* vpandn */
        emit_vex(VE(0xeb, 1, 1, 0) | L, XF_RVM, d, t, u, NOREG, -1);          /* vpor */
        return;
    }
    default:
        break;
    }
    ra = reg_of(i->a);
    rb = reg_of(i->b);
    if (op >= OP_FEQ && op <= OP_FGE) {
        /* vcmpps / vcmppd: 0 eq, 1 lt, 2 le, 4 neq (true where unordered, as != is) */
        int p = op == OP_FEQ ? 0 : op == OP_FNE ? 4 : op == OP_FLT || op == OP_FGT ? 1 : 2;
        if (op == OP_FGT || op == OP_FGE) {
            t = ra;
            ra = rb;
            rb = t;
        }
        emit_vex(VE(0xc2, 1, pd, 0) | L, XF_RVM, d, ra, rb, NOREG, p);
        return;
    }
    if (op >= OP_EQ && op <= OP_UGE) {
        /* vpcmpeq, vpcmpgt: "less" is "greater" turned round, "or equal" the opposite of the strict one turned round;
           without sign, both flipped in the top bit first */
        u32 eq = n == 8 ? VE(0x29, 2, 1, 0) : VE(n == 1 ? 0x74 : n == 2 ? 0x75 : 0x76, 1, 1, 0);
        u32 gt = n == 8 ? VE(0x37, 2, 1, 0) : VE(n == 1 ? 0x64 : n == 2 ? 0x65 : 0x66, 1, 1, 0);
        int sw = 0, neg = 0;
        if (op == OP_EQ || op == OP_NE) {
            if (op == OP_EQ) {
                emit_vex(eq | L, XF_RVM, d, ra, rb, NOREG, -1);
                return;
            }
            t = vtmp_w(wide);
            emit_vex(eq | L, XF_RVM, t, ra, rb, NOREG, -1);
            neg = 1;
        } else {
            if (op >= OP_ULT) {
                u32 bias = vsplat_w(wide, (u64)1 << (8 * n - 1), n), x = vtmp_w(wide), y = vtmp_w(wide);
                emit_vex(VE(0xef, 1, 1, 0) | L, XF_RVM, x, ra, bias, NOREG, -1);
                emit_vex(VE(0xef, 1, 1, 0) | L, XF_RVM, y, rb, bias, NOREG, -1);
                ra = x;
                rb = y;
                op += OP_SLT - OP_ULT;
            }
            switch (op) {
            case OP_SGT: break;
            case OP_SLT: sw = 1; break;
            case OP_SGE: sw = 1; neg = 1; break; /* a >= b: not (b > a) */
            default: neg = 1; break;              /* a <= b: not (a > b) */
            }
            if (sw) {
                t = ra;
                ra = rb;
                rb = t;
            }
            if (!neg) {
                emit_vex(gt | L, XF_RVM, d, ra, rb, NOREG, -1);
                return;
            }
            t = vtmp_w(wide);
            emit_vex(gt | L, XF_RVM, t, ra, rb, NOREG, -1);
        }
        u = vtmp_w(wide);
        emit(X_YONES, wide, u, NOREG, NOREG);
        emit_vex(VE(0xef, 1, 1, 0) | L, XF_RVM, d, t, u, NOREG, -1); /* not */
        return;
    }
    die("internal: x86-64 AVX instruction selection: op %d in %s", op, f->name);
}

/* An intrinsic (OP_XI): the instruction its table entry describes. */
static void sel_xi(u32 v)
{
    Ins *i = &f->ins[v];
    const X86I *x = &x86i_tab[i->c];
    u32 d = x->ret == XT_VOID ? NOREG : VREG0 + v, r[5], k, n = 0, enc = x->enc, t, t2;
    u32 *args = f->xargs + i->a;
    int imm = x->extra & 0x100 ? (int)(x->extra & 0xff) : -1;
    i64 c = 0;
    MIns *m;
    Addr a;

    zlane = -1; /* the table's encodings say W */
    for (k = 0; k < i->b && k < 5; k++)
        if (x->arg[k] == XT_IMM) {
            if (!const_of(args[k], &c))
                die("%s: an argument of _%s must be a constant", f->name, x->name);
            imm = (int)(c & 0xff);
        }
    switch (x->kind) {
    case XK_VEX:
        t = vec_mem_operand(v);
        if (t && fused[t] == FUSE_LOAD) {
            /* the r/m operand is in memory: the other source, if there is one, is vvvv */
            u32 other = NOREG;
            for (k = 0; k < i->b; k++)
                if (x->arg[k] != XT_IMM && args[k] != t)
                    other = reg_of(args[k]);
            emit_vex_load(enc, d, other, t, imm);
            return;
        }
        for (k = 0; k < i->b; k++)
            if (x->arg[k] != XT_IMM)
                r[n++] = reg_of(args[k]);
        for (k = n; k < 3; k++)
            r[k] = NOREG;
        if (x->form == XF_RVMS)
            emit_vex(enc, XF_RVM, d, r[1], r[0], NOREG, imm);
        else if (x->form == XF_DVM && XE_MAP(enc) == 2 && XE_OPC(enc) >= 0xa6 && XE_OPC(enc) <= 0xaf && n == 3)
            /* the FMA family (vfmadd213, vfmsub213, vfnmadd213, vfnmsub213, vfmaddsub213, vfmsubadd213): the
               encoding follows the registers, so c = fma(a, b, c) with d the addend is one 231 instruction (a loop's
               accumulator stays in its register), where the 213 form copied b into d first and the result back */
            emit_vex(enc, XF_FMAI, d, r[0], r[1], r[2], imm);
        else if (x->form == XF_DVM)
            /* b first into d, a as vvvv: the 213 form computes vvvv * d + rm, and a NaN in the first factor (vvvv)
               is the one that comes out, as clang places _mm256_fmadd_ps(a, b, c) */
            emit_vex(enc, XF_DVM, d, r[1], r[0], r[2], imm);
        else
            emit_vex(enc, x->form, d, r[0], r[1], r[2], imm);
        return;
    case XK_VLDM:
    case XK_VSTM:
        if (x->kind == XK_VSTM)
            t = reg_of(args[1]);
        else
            t = NOREG;
        addr_of(args[0], &a);
        m = emit(X_VEXM, x->kind == XK_VSTM, x->kind == XK_VSTM ? NOREG : d, t, a.base);
        m->s2 = a.idx;
        m->sym = a.sym;
        m->flags = a.flags;
        if (!fits32(a.off))
            die("%s: address offset out of range", f->name);
        m->imm = (i64)((u64)enc << 32 | (u32)a.off);
        return;
    case XK_MASKOP:
        emit(X_KMOVK, 0, NOREG, reg_of(args[1]), NOREG);
        {
            u32 sq38_ = reg_of(args[3]);
            u32 sq39_ = reg_of(args[2]);
            u32 sq40_ = reg_of(args[0]);
            emit_vex(enc, XF_DVMK, d, sq40_, sq39_, sq38_, imm);
        }
        return;
    case XK_KTEST:
        {
            u32 sq41_ = reg_of(args[1]);
            u32 sq42_ = reg_of(args[0]);
            m = emit(X_KTEST, 0, d, sq42_, sq41_);
        }
        m->imm = enc;
        m->cc = (u8)(x->ret == XT_U64 ? 8 : x->ret == XT_U32 ? 4 : 2);
        return;
    case XK_LO:
        emit(X_YMOVLO, 0, d, reg_of(args[0]), NOREG);
        return;
    case XK_BCAST128:
        t = reg_of(args[0]);
        emit_vex(VE(0x38, 3, 1, 0) | VE_L, XF_RVM, d, t, t, NOREG, 1); /* vinserti128 d, t, t, 1 */
        return;
    case XK_EXTRACT: {
        int bits = lane_bits((int)x->extra), per = 128 / bits;
        t = reg_of(args[0]);
        imm &= 256 / bits - 1;
        if (imm >= per) {
            t2 = new_vreg(1 | VC_V128);
            emit_vex(VE(0x39, 3, 1, 0) | VE_L, XF_MR, t2, t, NOREG, NOREG, 1); /* vextracti128 */
            t = t2;
            imm -= per;
        }
        if (bits == 16)
            emit_vex(VE(0xc5, 1, 1, 0), XF_RM, d, t, NOREG, NOREG, imm); /* vpextrw */
        else if (bits == 32 && imm == 0)
            emit_vex(VE(0x7e, 1, 1, 0), XF_MR, d, t, NOREG, NOREG, -1); /* vmovd */
        else
            emit_vex(VE(bits == 8 ? 0x14 : 0x16, 3, 1, bits == 64), XF_MR, d, t, NOREG, NOREG, imm); /* vpextrb / d / q */
        return;
    }
    case XK_TESTZ:
    case XK_TESTC:
        {
            u32 sq43_ = reg_of(args[1]);
            u32 sq44_ = reg_of(args[0]);
            emit_vex(enc, XF_TEST, NOREG, sq44_, sq43_, NOREG, -1);
        }
        m = emit(X_SETCC, 0, d, NOREG, NOREG);
        m->cc = x->kind == XK_TESTZ ? CC_E : CC_B;
        return;
    case XK_GATHER:
    case XK_MGATHER: {
        int masked = x->kind == XK_MGATHER;
        u32 src = masked ? reg_of(args[0]) : NOREG, base = reg_of(args[masked]), idx = reg_of(args[masked + 1]);
        if (imm != 1 && imm != 2 && imm != 4 && imm != 8)
            die("%s: the scale of _%s must be 1, 2, 4 or 8", f->name, x->name);
        if (masked)
            emit(X_MOV, 1, FSCR1, reg_of(args[3]), NOREG);
        m = emit(X_GATHER, masked, d, src, base);
        m->s2 = idx;
        m->flags |= MF_NOTS1; /* (the result apart from the index) */
        m->cc = (u8)imm;
        m->imm = enc;
        return;
    }
    case XK_CVTSH:
        t = new_vreg(1 | VC_V128);
        emit_vex(VE(0x6e, 1, 1, 0), XF_RM, t, reg_of(args[0]), NOREG, NOREG, -1); /* vmovd */
        emit_vex(enc, XF_RM, d, t, NOREG, NOREG, -1);                             /* vcvtph2ps */
        return;
    case XK_CVTSS_SH:
        t = new_vreg(1 | VC_V128);
        t2 = new_vreg(0);
        emit_vex(enc, XF_MR, t, reg_of(args[0]), NOREG, NOREG, imm); /* vcvtps2ph */
        emit_vex(VE(0x7e, 1, 1, 0), XF_MR, t2, t, NOREG, NOREG, -1); /* vmovd */
        emit(X_MOVZX16, 0, d, t2, NOREG);
        return;
    case XK_CPUID: {
        i64 leaf = 0, sub = 0, reg = 0;
        const_of(args[0], &leaf);
        const_of(args[1], &sub);
        const_of(args[2], &reg);
        m = emit(X_CPUID, 0, RAX, NOREG, NOREG);
        m->imm = (i64)((u64)(u32)leaf | (u64)(u32)sub << 32);
        m->cc = (u8)reg;
        emit(X_DEFREG, 1, RCX, NOREG, NOREG);
        emit(X_DEFREG, 1, RDX, NOREG, NOREG);
        emit(X_MOV, 1, d, RAX, NOREG);
        return;
    }
    case XK_RAW:
        m = emit(X_RAW, 0, NOREG, NOREG, NOREG);
        m->imm = enc;
        return;
    case XK_PREFETCH:
        addr_of(args[0], &a);
        m = emit(X_PREFETCH, 0, NOREG, a.base, a.idx);
        set_mem(m, &a);
        m->cc = (u8)(imm == 3 ? 1 : imm == 2 ? 2 : imm == 1 ? 3 : 0);
        return;
    }
    die("internal: intrinsic _%s reached the x86-64 back end", x->name);
}

/* ---- vectors (opt_vec.c's IT_V128 values) ---- */

#define VP66 (O_66 | O_0F)
#define VIMM(b) ((i64)1 << 40 | (i64)(u8)(b) << 32)

static int lane_bytes(int k)
{
    return mem_bytes[k];
}

static u32 vbin(u32 d, i64 code, u32 a, u32 b, int commut)
{
    MIns *m = emit(X_VBIN, commut, d, a, b);
    m->imm = code;
    return d;
}

static u32 vtmp(void)
{
    return new_vreg(3);
}

/* a vector of two 64-bit constants */
static u32 vconst(u32 d, u64 lo, u64 hi)
{
    u32 a, b;
    MIns *m;
    if (lo == hi && (lo == 0 || lo == ~(u64)0)) {
        m = emit(X_VONES, 0, d, NOREG, NOREG);
        m->imm = lo == 0;
        return d;
    }
    a = new_vreg(0);
    b = new_vreg(0);
    m = emit(X_MOVI, 1, a, NOREG, NOREG);
    m->imm = (i64)lo;
    m = emit(X_MOVI, 1, b, NOREG, NOREG);
    m->imm = (i64)hi;
    emit(X_VPAIR, 0, d, a, b);
    return d;
}

/* every lane of lane kind k with the constant c */
static u32 vsplat_const(u32 d, int k, u64 c)
{
    int n = lane_bytes(k);
    u64 x = n == 8 ? c : n == 4 ? (c & 0xffffffffU) * 0x100000001UL : n == 2 ? (c & 0xffff) * 0x0001000100010001UL : (c & 0xff) * 0x0101010101010101UL;
    return vconst(d, x, x);
}

static u32 vnot(u32 d, u32 a)
{
    u32 t = vtmp();
    emit(X_VONES, 0, t, NOREG, NOREG);
    return vbin(d, VP66 | 0xef, a, t, 1); /* pxor */
}

/* the opcode of pmaxub and its like for lanes of n bytes */
static i64 minmax_code(int op, int n)
{
    static const u32 codes[3][4] = {
        /* smax smin umax umin */
        { O_38 | 0x3c, O_38 | 0x38, 0xde, 0xda },        /* bytes */
        { 0xee, 0xea, O_38 | 0x3e, O_38 | 0x3a },        /* words */
        { O_38 | 0x3d, O_38 | 0x39, O_38 | 0x3f, O_38 | 0x3b }, /* dwords */
    };
    return VP66 | codes[n == 1 ? 0 : n == 2 ? 1 : 2][op - OP_VSMAX];
}

static void sel_vec(u32 v)
{
    Ins *i = &f->ins[v];
    u32 d = VREG0 + v, ra, rb;
    int k = i->mem, n = lane_bytes(k), fl = k == M_F32 || k == M_F64, sh = n == 1 ? 0 : n == 2 ? 1 : n == 4 ? 2 : 3;
    MIns *m;
    switch (i->op) {
    case OP_VLOAD:
        {
            u32 sq45_ = reg_of(i->b);
            u32 sq46_ = reg_of(i->a);
            m = emit(X_VLD, (i->flags & 0x80) != 0, d, sq46_, sq45_);
        }
        m->cc = i->flags & 0x7f;
        return;
    case OP_VSTORE:
        {
            u32 sq47_ = reg_of(i->a);
            u32 sq48_ = reg_of(i->b);
            m = emit(X_VST, (i->flags & 0x80) != 0, NOREG, sq48_, sq47_);
        }
        m->s2 = reg_of(i->c);
        m->cc = i->flags & 0x7f;
        return;
    case OP_VSPLAT: {
        u64 c;
        if (ir_is_const(f, i->a, &c)) {
            vsplat_const(d, k, c);
            return;
        }
        if (f->ins[i->a].op == OP_FCONST) {
            c = (u64)f->ins[i->a].a | (u64)f->ins[i->a].b << 32;
            vsplat_const(d, k, k == M_F32 ? c & 0xffffffffU : c);
            return;
        }
        m = emit(X_VSPLAT, is_fp(f->ins[i->a].ty), d, reg_of(i->a), NOREG);
        m->cc = (u8)k;
        return;
    }
    case OP_VIOTA: {
        u64 st = (u64)(i64)(i32)i->a;
        if (n == 8)
            vconst(d, 0, st);
        else
            vconst(d, (st & 0xffffffffU) << 32, ((st * 2) & 0xffffffffU) | ((st * 3) & 0xffffffffU) << 32);
        return;
    }
    case OP_VSUM:
        m = emit(X_VSUM, 0, d, reg_of(i->a), NOREG);
        m->cc = (u8)k;
        m->imm = i->flags;
        return;
    case OP_SELECT:
        {
            u32 sq49_ = reg_of(i->b);
            u32 sq50_ = reg_of(i->a);
            m = emit(X_VSEL, 0, d, sq50_, sq49_);
        }
        m->s2 = reg_of(i->c);
        return;
    case OP_SHL: case OP_SHR: case OP_SAR: {
        /* psllw pslld psllq, psrlw ..., psraw psrad: 66 0f 71..73 /6 /2 /4 */
        m = emit(X_VSHI, 0, d, reg_of(i->a), NOREG);
        m->imm = VP66 | (0x70 + sh);
        m->cc = i->op == OP_SHL ? 6 : i->op == OP_SHR ? 2 : 4;
        m->sym = f->ins[i->b].a;
        return;
    }
    case OP_VGATHER:
        {
            u32 sq51_ = reg_of(i->b);
            u32 sq52_ = reg_of(i->a);
            m = emit(X_VGATH, 0, d, sq52_, sq51_);
        }
        m->cc = i->flags;
        m->sym = i->c;
        return;
    case OP_VMATH: {
        /* sqrtps sqrtpd; roundps roundpd: down 9, up 10, toward zero 11, the current way 4 (12: without inexact) */
        static const u8 rnd[6] = { 0, 9, 10, 11, 4, 12 };
        m = emit(X_VUN, 0, d, reg_of(i->a), NOREG);
        m->imm = i->b == VM_SQRT ? (n == 8 ? VP66 : O_0F) | 0x51 : VP66 | O_3A | (n == 8 ? 0x09 : 0x08) | VIMM(rnd[i->b]);
        return;
    }
    case OP_SITOF: /* cvtdq2ps */
    case OP_FTOSI: /* cvttps2dq */
        m = emit(X_VUN, 0, d, reg_of(i->a), NOREG);
        m->imm = (i->op == OP_SITOF ? 0 : O_F3) | O_0F | 0x5b;
        return;
    case OP_NEG: {
        static const u8 psub[4] = { 0xf8, 0xf9, 0xfa, 0xfb };
        u32 z = vtmp();
        ra = reg_of(i->a);
        m = emit(X_VONES, 0, z, NOREG, NOREG);
        m->imm = 1; /* zeros */
        vbin(d, VP66 | psub[sh], z, ra, 0);
        return;
    }
    case OP_FNEG: {
        u32 t = vtmp();
        ra = reg_of(i->a);
        vsplat_const(t, k, k == M_F32 ? 0x80000000U : 0x8000000000000000UL);
        vbin(d, VP66 | 0xef, ra, t, 1);
        return;
    }
    default:
        break;
    }
    ra = reg_of(i->a);
    rb = reg_of(i->b);
    switch (i->op) {
    case OP_ADD: {
        static const u8 padd[4] = { 0xfc, 0xfd, 0xfe, 0xd4 };
        vbin(d, VP66 | padd[sh], ra, rb, 1);
        return;
    }
    case OP_SUB: {
        static const u8 psub[4] = { 0xf8, 0xf9, 0xfa, 0xfb };
        vbin(d, VP66 | psub[sh], ra, rb, 0);
        return;
    }
    case OP_MUL: vbin(d, n == 2 ? VP66 | 0xd5 : VP66 | O_38 | 0x40, ra, rb, 1); return; /* pmullw, pmulld */
    case OP_AND: vbin(d, VP66 | 0xdb, ra, rb, 1); return;
    case OP_OR: vbin(d, VP66 | 0xeb, ra, rb, 1); return;
    case OP_XOR: vbin(d, VP66 | 0xef, ra, rb, 1); return;
    case OP_FADD:
    case OP_FSUB:
        if (fused[i->a] == FUSE_FMA || fused[i->b] == FUSE_FMA) { /* (-ffp-contract) as the scalar a * b + c: one rounding */
            int left = fused[i->a] == FUSE_FMA;
            Ins *p = &f->ins[left ? i->a : i->b];
            u32 c2 = left ? i->b : i->a, L = i->ty == IT_V512 ? VE_Z : i->ty == IT_V256 ? VE_L : 0;
            u32 opc = i->op == OP_FADD ? 0xa8 : left ? 0xaa : 0xac; /* (packed) */
            {
                u32 sq53_ = reg_of(c2);
                u32 sq54_ = reg_of(p->b);
                u32 sq55_ = reg_of(p->a);
                emit_vex(VE(opc, 2, 1, n == 8) | L, XF_FMA, d, sq55_, sq54_, sq53_, -1);
            }
            return;
        }
        if (i->op == OP_FADD)
            vbin(d, (n == 8 ? VP66 : O_0F) | 0x58, ra, rb, 1);
        else
            vbin(d, (n == 8 ? VP66 : O_0F) | 0x5c, ra, rb, 0);
        return;
    case OP_FMUL:
        if (fused[v] == FUSE_FMA)
            return; /* in its user's vfmadd */
        vbin(d, (n == 8 ? VP66 : O_0F) | 0x59, ra, rb, 1);
        return;
    case OP_FDIV: vbin(d, (n == 8 ? VP66 : O_0F) | 0x5e, ra, rb, 0); return;
    case OP_VSMAX: case OP_VSMIN: case OP_VUMAX: case OP_VUMIN:
        if (fl) { /* maxps maxpd minps minpd (-ffast-math reductions) */
            vbin(d, (n == 8 ? VP66 : O_0F) | (i->op == OP_VSMAX ? 0x5f : 0x5d), ra, rb, 0); /* (the second where unordered: in order) */
            return;
        }
        vbin(d, minmax_code(i->op, n), ra, rb, 1);
        return;
    case OP_FEQ: case OP_FNE: case OP_FLT: case OP_FLE: case OP_FGT: case OP_FGE: {
        /* cmpps / cmppd: 0 eq, 1 lt, 2 le, 4 neq (true where unordered, as != is) */
        int p = i->op == OP_FEQ ? 0 : i->op == OP_FNE ? 4 : i->op == OP_FLT || i->op == OP_FGT ? 1 : 2;
        if (i->op == OP_FGT || i->op == OP_FGE) {
            u32 t = ra;
            ra = rb;
            rb = t;
        }
        vbin(d, (n == 8 ? VP66 : O_0F) | 0xc2 | VIMM(p), ra, rb, p == 0 || p == 4);
        return;
    }
    default:
        break;
    }
    if (i->op >= OP_EQ && i->op <= OP_UGE) {
        /* pcmpeq, pcmpgt: "less" is "greater" turned round, "or equal" the opposite of the strict one turned round;
           without sign, both flipped in the top bit first */
        static const u8 peq[3] = { 0x74, 0x75, 0x76 }, pgt[3] = { 0x64, 0x65, 0x66 };
        int op = i->op, sw = 0, neg = 0;
        if (op == OP_EQ || op == OP_NE) {
            /* 64-bit lanes (opt_vec's search loops: while (a[i] != x) on longs or pointers): pcmpeqq with SSE4.1, else the
               dwords compared and each one anded with its other half. (peq[3] was read past its end before: the byte after
               the table, which is whatever the compiler that built mcc put there, paddb or pcmpgtb.) */
            u32 e = op == OP_NE ? vtmp() : d;
            if (n == 8 && opt_x64_sse41) {
                vbin(e, VP66 | O_38 | 0x29, ra, rb, 1); /* pcmpeqq */
            } else if (n == 8) {
                u32 t = vtmp(), u = vtmp();
                vbin(t, VP66 | 0x76, ra, rb, 1);  /* pcmpeqd */
                m = emit(X_VUN, 0, u, t, NOREG);
                m->imm = VP66 | 0x70 | VIMM(0xb1); /* pshufd: the dwords of each qword swapped */
                vbin(e, VP66 | 0xdb, t, u, 1);   /* pand */
            } else {
                vbin(e, VP66 | peq[sh], ra, rb, 1);
            }
            if (op == OP_NE)
                vnot(d, e);
            return;
        }
        if (n == 8)
            die("internal: x86-64 vector instruction selection: 64-bit lanes compared by order in %s", f->name);
        if (op >= OP_ULT) {
            u32 bias = vtmp(), x = vtmp(), y = vtmp();
            vsplat_const(bias, k, (u64)1 << (8 * n - 1));
            vbin(x, VP66 | 0xef, ra, bias, 1);
            vbin(y, VP66 | 0xef, rb, bias, 1);
            ra = x;
            rb = y;
            op += OP_SLT - OP_ULT;
        }
        switch (op) {
        case OP_SGT: break;
        case OP_SLT: sw = 1; break;
        case OP_SGE: sw = 1; neg = 1; break; /* a >= b: not (b > a) */
        default: neg = 1; break;              /* a <= b: not (a > b) */
        }
        if (sw) {
            u32 t = ra;
            ra = rb;
            rb = t;
        }
        if (neg) {
            u32 t = vtmp();
            vbin(t, VP66 | pgt[sh], ra, rb, 0);
            vnot(d, t);
        } else {
            vbin(d, VP66 | pgt[sh], ra, rb, 0);
        }
        return;
    }
    (void)fl;
    die("internal: x86-64 vector instruction selection: op %d in %s", i->op, f->name);
}

static void sel_ins(u32 v)
{
    Ins *i = &f->ins[v];
    u32 d = VREG0 + v;
    int w = is_w(i->ty), op = 0;
    i64 c;
    MIns *m;
    Addr a;

    if (avx_takes(v)) {
        sel_avx(v);
        return;
    }
    if ((i->ty == IT_V128 && i->op != OP_PARAM && i->op != OP_CALL &&
         !(i->op == OP_SELECT && !is_vec(f->ins[i->a].ty))) ||
        i->op == OP_VSTORE || i->op == OP_VSUM) {
        sel_vec(v);
        return;
    }

    switch (i->op) {
    case OP_PARAM:
        return; /* handled at function entry */
    case OP_ADD:
    case OP_SUB:
        if (fused[v])
            return;
        if (const_of(i->b, &c) && fits32(c) && c != -0x7fffffffL - 1) {
            m = emit(X_ADDI, w, d, reg_of(i->a), NOREG);
            m->imm = i->op == OP_ADD ? c : -c;
            return;
        }
        if (i->op == OP_ADD && (fused[i->b] == FUSE_SKIP || fused[i->a] == FUSE_SKIP)) {
            /* lea d, [a + b * 2^k] */
            u32 y = fused[i->b] == FUSE_SKIP ? i->b : i->a, x = y == i->b ? i->a : i->b;
            u64 sh = 0;
            ir_is_const(f, f->ins[y].b, &sh);
            {
                u32 sq56_ = reg_of(f->ins[y].a);
                u32 sq57_ = reg_of(x);
                m = emit(X_LEAX, w, d, sq57_, sq56_);
            }
            m->imm = (i64)sh;
            return;
        }
        op = i->op == OP_ADD ? X_ADD : X_SUB;
        goto binary;
    case OP_MUL:
        if (const_of(i->b, &c) && fits32(c)) {
            m = emit(X_IMULI, w, d, reg_of(i->a), NOREG);
            m->imm = c;
            return;
        }
        op = X_IMUL;
        goto binary;
    case OP_FADD:
    case OP_FSUB:
        if (fused[i->a] == FUSE_FMA || fused[i->b] == FUSE_FMA) {
            /* (-ffp-contract) a * b + c in one rounding: the 213 form, d = s1 * s0 + s2 with s0 first in d */
            int left = fused[i->a] == FUSE_FMA, dbl = i->ty == IT_F64;
            Ins *p = &f->ins[left ? i->a : i->b];
            u32 c2 = left ? i->b : i->a;
            /* a*b + c: vfmadd (a9); a*b - c: vfmsub (ab); c - a*b: vfnmadd (ad) */
            u32 opc = i->op == OP_FADD ? 0xa9 : left ? 0xab : 0xad;
            {
                u32 sq58_ = reg_of(c2);
                u32 sq59_ = reg_of(p->b);
                u32 sq60_ = reg_of(p->a);
                emit_vex(VE(opc, 2, 1, dbl), XF_FMA, d, sq60_, sq59_, sq58_, -1);
            }
            return;
        }
        op = i->op == OP_FADD ? X_FADD : X_FSUB;
        goto binary;
    case OP_FMUL:
        if (fused[v] == FUSE_FMA)
            return; /* in its user's vfmadd */
        op = X_FMUL;
        goto binary;
    case OP_FDIV: op = X_FDIV; goto binary;
    binary: {
        u32 ra;
        if (fused[i->a] == FUSE_LOAD || fused[i->b] == FUSE_LOAD) {
            int left = fused[i->a] == FUSE_LOAD;
            ra = reg_of(left ? i->b : i->a);
            addr_of(f->ins[left ? i->a : i->b].a, &a);
            switch (op) {
            case X_ADD: op = X_ADDM; break;
            case X_SUB: op = X_SUBM; break;
            case X_IMUL: op = X_IMULM; break;
            case X_AND: op = X_ANDM; break;
            case X_OR: op = X_ORM; break;
            case X_XOR: op = X_XORM; break;
            case X_FADD: op = X_FADDM; break;
            case X_FSUB: op = X_FSUBM; break;
            case X_FMUL: op = X_FMULM; break;
            default: op = X_FDIVM; break;
            }
            m = emit(op, i->ty == IT_I64 || i->ty == IT_F64, d, ra, a.base);
            m->s2 = a.idx;
            set_mem(m, &a);
            return;
        }
        if (op == X_FADD || op == X_FSUB || op == X_FMUL || op == X_FDIV) {
            /* a constant operand straight from the constant section: no register for it (a DCT has dozens) */
            int cb = f->ins[i->b].op == OP_FCONST, ca = !cb && (op == X_FADD || op == X_FMUL) && f->ins[i->a].op == OP_FCONST;
            if (cb || ca) {
                Ins *k = &f->ins[ca ? i->a : i->b];
                Addr ka;
                memset(&ka, 0, sizeof ka);
                ka.base = ka.idx = NOREG;
                ka.flags = XF_SYM;
                ka.sym = fconst_sym(w ? ((u64)k->a | (u64)k->b << 32) : k->a, w ? 8 : 4);
                switch (op) {
                case X_FADD: op = X_FADDM; break;
                case X_FSUB: op = X_FSUBM; break;
                case X_FMUL: op = X_FMULM; break;
                default: op = X_FDIVM; break;
                }
                m = emit(op, w, d, reg_of(ca ? i->b : i->a), NOREG);
                m->s2 = NOREG;
                set_mem(m, &ka);
                return;
            }
        }
        ra = reg_of(i->a);
        m = emit(op, w, d, ra, reg_of(i->b));
        if (op == X_FSUB || op == X_FDIV || op == X_SUB)
            m->flags |= MF_NOTS1;
        return;
    }
    case OP_SDIV:
    case OP_UDIV:
    case OP_SREM:
    case OP_UREM: {
        int sgn = i->op == OP_SDIV || i->op == OP_SREM, rem = i->op == OP_SREM || i->op == OP_UREM;
        u32 ra, rb, pv;
        if (fused[v] == FUSE_DIVR)
            return; /* the earlier division set it */
        pv = div_pair(v, 0);
        ra = reg_of(i->a), rb = reg_of(i->b);
        emit(X_MOV, 1, RAX, ra, NOREG);
        if (sgn) {
            m = emit(X_CQO, w, RDX, NOREG, NOREG);
            m->pmask = BIT(RAX);
        } else {
            m = emit(X_MOVI, 0, RDX, NOREG, NOREG);
            m->imm = 0;
        }
        m = emit(sgn ? X_IDIV : X_DIV, w, RAX, rb, NOREG);
        m->pmask = BIT(RAX) | BIT(RDX);
        emit(X_DEFREG, 1, RDX, NOREG, NOREG);
        emit(X_MOV, 1, d, rem ? RDX : RAX, NOREG);
        if (pv && fused[pv] == FUSE_DIVR)
            emit(X_MOV, 1, VREG0 + pv, rem ? RAX : RDX, NOREG);
        return;
    }
    case OP_UMULH:
    case OP_SMULH: {
        u32 ra = reg_of(i->a), rb = reg_of(i->b);
        emit(X_MOV, 1, RAX, ra, NOREG);
        m = emit(i->op == OP_UMULH ? X_MULH : X_IMULH, 1, RDX, rb, NOREG);
        m->pmask = BIT(RAX);
        emit(X_DEFREG, 1, RAX, NOREG, NOREG);
        emit(X_MOV, 1, d, RDX, NOREG);
        return;
    }
    case OP_AND:
    case OP_OR:
    case OP_XOR:
        if (fused[v])
            return;
        op = i->op == OP_AND ? X_AND : i->op == OP_OR ? X_OR : X_XOR;
        if (i->op == OP_AND && (fused[i->a] == FUSE_BZHI || fused[i->b] == FUSE_BZHI)) {
            u32 mk = fused[i->a] == FUSE_BZHI ? i->a : i->b, x = mk == i->a ? i->b : i->a;
            u32 n = f->ins[f->ins[mk].a].b;
            {
                u32 sq61_ = reg_of(x);
                u32 sq62_ = reg_of(n);
                emit_vex(VE(0xf5, 2, 0, w), XF_RVM, d, sq62_, sq61_, NOREG, -1); /* bzhi d, x, n */
            }
            return;
        }
        if (const_of(i->b, &c)) {
            if (i->op == OP_AND && w && c == 0xffffffffL) {
                emit(X_MOVZXD, 0, d, reg_of(i->a), NOREG);
                return;
            }
            if (fits32(c)) {
                m = emit(op + (X_ANDI - X_AND), w, d, reg_of(i->a), NOREG);
                m->imm = c;
                return;
            }
        }
        goto binary;
    case OP_SHL:
    case OP_SHR:
    case OP_SAR:
        if (fused[v])
            return;
        op = i->op == OP_SHL ? X_SHL : i->op == OP_SHR ? X_SHR : X_SAR;
        if (const_of(i->b, &c)) {
            m = emit(op + (X_SHLI - X_SHL), w, d, reg_of(i->a), NOREG);
            m->imm = c & (w ? 63 : 31);
            return;
        } else if (opt_x64_bmi2) {
            /* BMI2: three operands, any count register (no copy to rcx, nothing tied), the flags left alone; the
               count is taken mod 32 / 64 as shl's */
            {
                u32 sq63_ = reg_of(i->a);
                u32 sq64_ = reg_of(i->b);
                emit_vex(VE(0xf7, 2, op == X_SHL ? 1 : op == X_SHR ? 3 : 2, w), XF_RVM, d, sq64_, sq63_, NOREG, -1);
            }
        } else {
            u32 ra = reg_of(i->a);
            move_to(RCX, i->b);
            m = emit(op, w, d, ra, NOREG);
            m->pmask = BIT(RCX);
        }
        return;
    case OP_NEG: op = X_NEG; goto unary;
    case OP_NOT: op = X_NOT; goto unary;
    case OP_FNEG: op = X_FNEG; goto unary;
    case OP_CLZ: op = X_CLZ; goto unary;
    case OP_CTZ: op = X_BSF; goto unary;
    case OP_POPCNT: op = X_POPCNT; goto unary;
    case OP_BSWAP: op = X_BSWAP; goto unary;
    case OP_ASMOUT:
        return; /* moved out of its register where the assembly is */
    case OP_BYVAL:
    case OP_PIN:
        move_to(d, i->a);
        return;
    case OP_TLS:
        if (f->ins[i->a].op != OP_ADDR)
            die("internal: thread-local address of no symbol");
        {
            /* how the object is found: from the thread pointer at an offset the linker knows (an executable's own),
               at an offset read from a slot (an object loaded with the program), or by asking __tls_get_addr with the
               module and the offset in it (any object) */
            u32 sym = f->ins[i->a].a;
            ObjSym *os = &obj->syms[sym];
            int own = os->sec < 0xfff0 || os->hidden == 2 || os->hidden == 3 || !(os->global || os->weak);
            int model = opt_tls_model ? opt_tls_model : opt_pic ? TLS_GD : TLS_IE;
            if (!opt_pic && own && model != TLS_LE)
                model = TLS_LE;
            if (model == TLS_GD || model == TLS_LD) {
                m = emit(X_TLS, 1, NOREG, NOREG, NOREG);
                m->sym = sym;
                m->imm = (i32)f->ins[i->a].b;
                m->cc = 2;
                m->flags = MF_CALL;
                has_calls = 1;
                runtime_sym("__tls_get_addr", &sym_tlsga);
                emit(X_MOV, 1, d, RAX, NOREG);
                return;
            }
            m = emit(X_TLS, 1, d, NOREG, NOREG);
            m->sym = sym;
            m->imm = (i32)f->ins[i->a].b;
            m->cc = (u8)(model == TLS_IE);
        }
        return;
    case OP_FRAMEADDR:
        m = emit(X_FRAMEADDR, 1, d, NOREG, NOREG);
        m->imm = i->a;
        if (i->a < 2)
            uses_fp = 1;
        return;
    case OP_SEXT8: op = X_MOVSX8; goto ext;
    case OP_SEXT16: op = X_MOVSX16; goto ext;
    case OP_ZEXT8: op = X_MOVZX8; goto ext;
    case OP_ZEXT16: op = X_MOVZX16; goto ext;
    ext:
        if (fused[v] == FUSE_MOV) {
            emit(X_MOV, 1, d, reg_of(i->a), NOREG);
            return;
        }
        goto unary;
    case OP_SEXT32:
        if (fused[v])
            return;
        op = X_MOVSXD;
        goto unary;
    case OP_ZEXT32:
        if (fused[v])
            return;
        op = X_MOVZXD;
        w = 0;
        goto unary;
    case OP_TRUNC:
        if (fused[v])
            return;
        op = X_MOV;
        w = 1;
        goto unary;
    unary:
        emit(op, w, d, reg_of(i->a), NOREG);
        return;
    case OP_SITOF:
    case OP_UITOF:
        /* (an unsigned 32-bit value known not to have its top bit set, a byte say: the signed conversion, with no
           widening copy first) */
        m = emit(i->op == OP_SITOF || (f->ins[i->a].ty == IT_I32 && ir_nonneg(f, i->a)) ? X_SITOF : X_UITOF, w, d, reg_of(i->a),
                 NOREG);
        m->cc = f->ins[i->a].ty == IT_I64;
        return;
    case OP_FTOSI:
    case OP_FTOUI:
        m = emit(i->op == OP_FTOSI ? X_FTOSI : X_FTOUI, w, d, reg_of(i->a), NOREG);
        m->cc = f->ins[i->a].ty == IT_F64;
        return;
    case OP_FEXT:
    case OP_FTRUNC:
        emit(X_FCVT, w, d, reg_of(i->a), NOREG);
        return;
    case OP_BITCAST: /* i32 <-> f32, i64 <-> f64: the bits in the other register file */
        m = emit(X_BITCAST, i->ty == IT_I64 || i->ty == IT_F64, d, reg_of(i->a), NOREG);
        m->cc = i->ty == IT_F32 || i->ty == IT_F64;
        return;
    case OP_LOAD:
        if (fused[v] == FUSE_LOAD)
            return;
        addr_of(i->a, &a);
        emit_load(d, &a, (i->flags & 0x80) ? LOAD_SIGNED32 : i->mem);
        return;
    case OP_STORE: {
        Ins *bi = &f->ins[i->b];
        u64 bits = (u64)bi->a | ((u64)bi->b << 32);
        if (fused[i->b] == FUSE_RMW) {
            int alu = bi->op == OP_ADD ? 0 : bi->op == OP_OR ? 1 : bi->op == OP_AND ? 4 : bi->op == OP_SUB ? 5 : 6;
            u32 other = fused[bi->a] == FUSE_LOAD ? bi->b : bi->a;
            if (const_of(other, &c)) {
                addr_of(i->a, &a);
                m = emit(X_RMWI, alu, NOREG, NOREG, a.base);
                m->s2 = a.idx;
                m->cc = i->mem;
                set_mem(m, &a);
                m->imm = (i64)(((u64)c << 32) | (u32)a.off);
            } else {
                u32 val = reg_of(other);
                addr_of(i->a, &a);
                m = emit(X_RMW, alu, NOREG, val, a.base);
                m->s2 = a.idx;
                m->cc = i->mem;
                set_mem(m, &a);
            }
            return;
        }
        if (const_of(i->b, &c) && (i->mem < M_64 || fits32(c))) {
            addr_of(i->a, &a);
            emit_store_imm(c, &a, i->mem);
        } else if (bi->op == OP_FCONST && (i->mem == M_F32 || fits32((i64)bits))) {
            addr_of(i->a, &a);
            emit_store_imm((i64)bits, &a, i->mem == M_F32 ? M_32 : M_64);
        } else {
            u32 val = reg_of(i->b);
            addr_of(i->a, &a);
            emit_store(val, &a, i->mem);
        }
        return;
    }
    case OP_CALL:
        sel_call(v);
        return;
    case OP_MEMCPY:
    case OP_MEMZERO:
        sel_block_op(v);
        return;
    case OP_VASTART:
        m = emit(X_SLOTADDR, 1, d, NOREG, NOREG);
        if (i->a == 0) {
            m->sym = ARGSLOT;
            m->imm = named_stack;
            uses_args = 1;
        } else {
            m->sym = va_slot; /* where the argument registers were saved */
        }
        return;
    case OP_SELECT: {
        u32 rb, rc;
        int cc;
        if (is_xmm(i->ty) && (f->ins[i->a].op == OP_FLT || f->ins[i->a].op == OP_FGT) && fused[i->a] == FUSE_CMP) {
            /* p < q ? p : q is minss p, q and p > q ? p : q maxss p, q, NaNs and signed zeros included (the second
               operand when unordered or equal); with the arms the other way round, the other one of q, p */
            Ins *c = &f->ins[i->a];
            int lt = c->op == OP_FLT;
            if (i->b == c->a && i->c == c->b) {
                {
                    u32 sq65_ = reg_of(c->b);
                    u32 sq66_ = reg_of(c->a);
                    emit(lt ? X_FMIN : X_FMAX, w, d, sq66_, sq65_);
                }
                return;
            }
            if (i->b == c->b && i->c == c->a) {
                {
                    u32 sq67_ = reg_of(c->a);
                    u32 sq68_ = reg_of(c->b);
                    emit(lt ? X_FMAX : X_FMIN, w, d, sq68_, sq67_);
                }
                return;
            }
        }
        if (vex3 && is_fp(i->ty) && f->ins[i->a].op >= OP_FEQ && f->ins[i->a].op <= OP_FGE && fused[i->a] == FUSE_CMP &&
            f->ins[f->ins[i->a].a].ty == i->ty && !getenv("MCC_NOFBLEND")) {
            /* a float chosen by a comparison of floats of its width: the comparison as a mask (vcmpss / sd, the quiet
               predicates: what ucomiss tests), then vblendvps / pd. No branch round a copy. */
            static const u8 pred[6] = { 0x00, 0x04, 0x11, 0x12, 0x1e, 0x1d }; /* eq_oq neq_uq lt_oq le_oq gt_oq ge_oq */
            Ins *c = &f->ins[i->a];
            u32 mask = new_vreg(1), ca, cb;
            rb = reg_of(i->b);
            rc = reg_of(i->c);
            ca = reg_of(c->a);
            cb = reg_of(c->b);
            emit_vex(VE(0xc2, 1, w ? 3 : 2, 0), XF_RVM, mask, ca, cb, NOREG, pred[c->op - OP_FEQ]);
            emit_vex(VE(w ? 0x4b : 0x4a, 3, 1, 0), XF_RVMR, d, rc, rb, mask, -1);
            return;
        }
        rb = reg_of(i->b);
        rc = reg_of(i->c);
        cc = emit_cond(i->a);
        m = emit(is_xmm(i->ty) ? X_FSEL : X_CMOV, w, d, rb, rc);
        m->cc = (u8)cc;
        return;
    }
    default:
        if (is_compare(i->op)) {
            if (fused[v])
                return;
            op = emit_compare(v);
            m = emit(X_SETCC, 0, d, NOREG, NOREG);
            m->cc = (u8)op;
            return;
        }
        die("internal: x86-64 instruction selection: op %d in %s", i->op, f->name);
    }
}

/* Copies for the phis of successor s along the edge from block b. */
static void sel_phi_moves(u32 b, u32 s)
{
    Block *sb = &f->blk[s];
    u32 k, p, pred = 0;
    Buf tmp;
    u32 n = 0;

    if (!sb->phis)
        return;
    for (k = 0; k < sb->npreds; k++)
        if (sb->preds[k] == b)
            pred = k;
    memset(&tmp, 0, sizeof tmp);
    /* a source that is itself overwritten by this parallel copy is saved first. The source is looked at as the
       register it is: a value that only names another's register (FUSE_ALIAS: (int) of a 64-bit phi of this block,
       as iv_widen leaves the old counter) is that phi here, or the phi was written before its low half was read:
       "to = j" round a loop counting j down gave the next j (sass/px_ra.c's ra_ldlup, tests/x64c/phialias.c) */
    for (p = sb->phis; p; p = f->ins[p].next) {
        u32 src = f->xargs[f->ins[p].a + pred], t = NOREG;
        while (fused[src] == FUSE_ALIAS)
            src = f->ins[src].a;
        if (src != p && f->ins[src].op == OP_PHI && f->ins[src].blk == s) {
            t = new_vreg(cls_of(f->ins[src].ty));
            emit(X_MOV, 1, t, VREG0 + src, NOREG);
        }
        buf_put(&tmp, &t, sizeof t);
    }
    for (p = sb->phis; p; p = f->ins[p].next, n++) {
        u32 src = f->xargs[f->ins[p].a + pred], t;
        memcpy(&t, tmp.p + n * sizeof(u32), sizeof t);
        while (fused[src] == FUSE_ALIAS)
            src = f->ins[src].a;
        if (src == p)
            continue;
        if (t != NOREG)
            emit(X_MOV, 1, VREG0 + p, t, NOREG);
        else
            move_to(VREG0 + p, src);
    }
    buf_free(&tmp);
}

static int br2_lazy(u32 v);

static void sel_term(u32 b, u32 next)
{
    Block *bb = &f->blk[b];
    MIns *m;
    Addr ra;
    switch (bb->term) {
    case TERM_JMP:
        sel_phi_moves(b, bb->succ[0]);
        if (bb->succ[0] != next) {
            m = emit(X_JMP, 0, NOREG, NOREG, NOREG);
            m->imm = blk_index[bb->succ[0]];
        }
        break;
    case TERM_BR: {
        u32 t = bb->succ[0], e = bb->succ[1];
        int cc;
        if (fused[bb->arg] == FUSE_BR2) {
            /* all but the last comparison: an and leaves for e where one fails, an or for t where one holds */
            u32 lv[BR2_MAX], nl, n2;
            int isand = f->ins[bb->arg].op == OP_AND;
            for (n2 = 0; n2 < BR2_MAX; n2++)
                lv[n2] = 0;
            nl = br2_leaves(bb->arg, f->ins[bb->arg].op, lv, 0, 1, b);
            /* what a later leaf would make on its way only (a constant, an address): made here, for every way */
            for (n2 = 1; n2 < nl; n2++) {
                Ins *li = &f->ins[lv[n2]];
                if (is_compare(li->op) && br2_lazy(lv[n2])) {
                    if (is_floating(li->a))
                        reg_of(li->a);
                    if (is_floating(li->b))
                        reg_of(li->b);
                }
            }
            for (n2 = 0; n2 + 1 < nl; n2++) {
                cc = emit_cond(lv[n2]);
                m = emit(X_JCC, 0, NOREG, NOREG, NOREG);
                m->cc = (u8)(isand ? cc ^ 1 : cc);
                m->imm = blk_index[isand ? e : t];
            }
            cc = emit_cond(lv[nl - 1]);
        } else {
            cc = emit_cond(bb->arg);
        }
        if (t != next && e != next && f->blk[e].freq > f->blk[t].freq && f->blk[t].freq) {
            /* neither follows: the conditional branch goes to the likelier one */
            cc ^= 1;
            t = e;
            e = bb->succ[0];
        } else if (t == next) {
            cc ^= 1;
            t = e;
            e = next;
        }
        m = emit(X_JCC, 0, NOREG, NOREG, NOREG);
        m->cc = (u8)cc;
        m->imm = blk_index[t];
        if (e != next) {
            m = emit(X_JMP, 0, NOREG, NOREG, NOREG);
            m->imm = blk_index[e];
        }
        break;
    }
    case TERM_RET:
        if (f->has_sret > 1) {
            /* a small record: its two halves, each in the next register of its class */
            u32 size = (f->has_sret & 0x3f) - 1;
            u32 r0 = f->has_sret & 0x40 ? XMM0 : RAX;
            u32 r1 = f->has_sret & 0x80 ? (f->has_sret & 0x40 ? XMM0 + 1 : XMM0) : (f->has_sret & 0x40 ? RAX : RDX);
            slot_addr(&ra, ret_slot, 0);
            emit_load(r0, &ra, r0 >= XMM0 ? M_F64 : M_64);
            if (size > 8) {
                ra.off = 8;
                emit_load(r1, &ra, r1 >= XMM0 ? M_F64 : M_64);
            }
            m = emit(X_RET, 0, NOREG, NOREG, NOREG);
            m->pmask = BIT(r0) | (size > 8 ? BIT(r1) : 0);
        } else if (f->has_sret == 1) {
            /* the address the caller gave for the record goes back to it */
            slot_addr(&ra, sret_slot, 0);
            emit_load(RAX, &ra, M_64);
            m = emit(X_RET, 0, NOREG, NOREG, NOREG);
            m->pmask = BIT(RAX);
        } else if (bb->arg) {
            u32 r = is_xmm(f->ins[bb->arg].ty) ? XMM0 : RAX;
            move_to(r, bb->arg);
            m = emit(X_RET, 0, NOREG, NOREG, NOREG);
            m->pmask = BIT(r);
            m->cc = (u8)(f->ins[bb->arg].ty == IT_V256 || f->ins[bb->arg].ty == IT_V512); /* the result is in ymm0 / zmm0: no vzeroupper */
        } else {
            emit(X_RET, 0, NOREG, NOREG, NOREG);
        }
        break;
    default:
        emit(X_RET, 0, NOREG, NOREG, NOREG);
        break;
    }
}

/* ---- IR preparation ---- */

static void split_critical_edges(void)
{
    u32 b, k, nblk = f->nblk;
    for (b = 1; b < nblk; b++) {
        if (!f->blk[b].phis || f->blk[b].npreds < 2)
            continue;
        for (k = 0; k < f->blk[b].npreds; k++) {
            u32 p = f->blk[b].preds[k], n, s;
            if (f->blk[p].term != TERM_BR)
                continue;
            n = ir_new_block(f);
            f->blk[n].term = TERM_JMP;
            f->blk[n].succ[0] = b;
            f->blk[n].flag = 1;
            if (f->blk[p].freq && f->blk[b].freq)
                f->blk[n].freq = f->blk[p].freq < f->blk[b].freq ? f->blk[p].freq : f->blk[b].freq;
            ir_add_pred(f, n, p);
            f->blk[b].preds[k] = n;
            for (s = 0; s < 2; s++)
                if (f->blk[p].succ[s] == b) {
                    f->blk[p].succ[s] = n;
                    break; /* both ways to b: each gets a block of its own */
                }
        }
    }
}

static u32 rpo_n;

static void rpo_visit(u32 b)
{
    /* iterative depth-first search; blocks are numbered in postorder */
    u32 *stack = (u32 *)xmalloc(f->nblk * 2 * sizeof(u32));
    u32 sp = 0;
    stack[sp++] = b;
    stack[sp++] = 0;
    f->blk[b].flag = 2;
    while (sp) {
        u32 k = stack[sp - 1], cb = stack[sp - 2];
        Block *bb = &f->blk[cb];
        u32 ns = bb->term == TERM_BR ? 2 : bb->term == TERM_JMP ? 1 : 0;
        if (k < ns) {
            /* visit the fall-through candidate (succ[1]) last so it follows in RPO */
            u32 s = bb->succ[ns - 1 - k];
            stack[sp - 1] = k + 1;
            if (f->blk[s].flag != 2) {
                f->blk[s].flag = 2;
                stack[sp++] = s;
                stack[sp++] = 0;
            }
        } else {
            layout[rpo_n++] = cb;
            sp -= 2;
        }
    }
    free(stack);
}

/* ---- layout from a profile ----
   Blocks are joined into chains along the edges taken most often, heaviest
   first, so the common path through the function falls through. Chains keep
   the order their first blocks had, except that those never executed go to
   the end of the function. */

typedef struct Edge {
    u32 w, from, to, n;
} Edge;

static int edge_cmp(const void *a, const void *b)
{
    const Edge *x = (const Edge *)a, *y = (const Edge *)b;
    if (x->w != y->w)
        return x->w > y->w ? -1 : 1;
    return x->n < y->n ? -1 : x->n > y->n;
}

#define COUNT(b) (f->blk[b].freq ? f->blk[b].freq - 1 : 1)

static int opt_noedgew = -1; /* MCC_NOEDGEW: a branch edge into a block of several predecessors weighs min(b, t) again */

static void profile_layout(void)
{
    Edge *e = (Edge *)xmalloc((size_t)nlayout * 2 * sizeof(Edge));
    u32 *chain = (u32 *)xmalloc((size_t)f->nblk * 4 * sizeof(u32)); /* chain a block is in, by its first block */
    u32 *next = chain + f->nblk, *tail = next + f->nblk, *out = tail + f->nblk;
    u32 k, s, ne = 0, n = 0, pass;
    if (opt_noedgew < 0)
        opt_noedgew = getenv("MCC_NOEDGEW") != 0;
    for (k = 0; k < nlayout; k++) {
        u32 b = layout[k];
        Block *bb = &f->blk[b];
        u32 ns = bb->term == TERM_BR ? 2 : bb->term == TERM_JMP ? 1 : 0;
        chain[b] = tail[b] = b;
        next[b] = 0;
        for (s = 0; s < ns; s++) {
            u32 t = bb->succ[s], w;
            if (ns == 2 && bb->succ[0] == bb->succ[1] && s)
                break;
            w = f->blk[t].npreds == 1 ? COUNT(t) : ns == 1 ? COUNT(b) : COUNT(b) < COUNT(t) ? COUNT(b) : COUNT(t);
            if (ns == 2 && f->blk[t].npreds > 1 && f->blk[bb->succ[1 - s]].npreds == 1 && !opt_noedgew) {
                /* the other way's block is entered from b alone, so its count is that edge's: this edge takes the rest
                   (was min(b, t): a branch to a loop's latch outweighed the loop's body and the body went out of line) */
                u32 o = COUNT(bb->succ[1 - s]);
                w = COUNT(b) > o ? COUNT(b) - o : 0;
            }
            if (!w && (COUNT(b) || COUNT(t)))
                continue; /* nothing cold goes on the end of a path that runs */
            e[ne].w = w;
            e[ne].from = b;
            e[ne].to = t;
            e[ne].n = ne;
            ne++;
        }
    }
    qsort(e, ne, sizeof(Edge), edge_cmp);
    for (k = 0; k < ne; k++) {
        u32 a = e[k].from, b = e[k].to, ca = chain[a], cb = chain[b];
        if (b == 1 || ca == cb || tail[ca] != a || cb != b)
            continue;
        next[a] = b;
        tail[ca] = tail[cb];
        for (; b; b = next[b])
            chain[b] = ca;
    }
    for (pass = 0; pass < 2; pass++) {
        for (k = 0; k < nlayout; k++) {
            u32 b = layout[k], cold = 1;
            if (chain[b] != b)
                continue;
            for (s = b; s; s = next[s])
                if (COUNT(s))
                    cold = 0;
            if (cold != pass)
                continue;
            for (s = b; s; s = next[s])
                out[n++] = s;
        }
    }
    memcpy(layout, out, nlayout * sizeof(u32));
    free(e);
    free(chain);
}

/* How likely is the branch at the end of b to go to its first successor,
   in sixteenths? A guess from the shape of the code; the weights were fitted
   to profiles of mcc compiling itself, where they call 63% of executed
   branches right (a coin calls 45%, the profile itself 81%). */
static int opt_norotexit = -1; /* MCC_NOROTEXIT: a rotated header's way out to a return stays where it was */
static int opt_norotkeep = -1; /* MCC_NOROTKEEP: loop rotation moves a header the chains placed (as before) */

/* is t a successor of b? */
static int is_succ(u32 b, u32 t)
{
    const Block *bb = &f->blk[b];
    return (bb->term == TERM_JMP && bb->succ[0] == t) || (bb->term == TERM_BR && (bb->succ[0] == t || bb->succ[1] == t));
}

static u32 branch_chance(u32 b)
{
    Block *bb = &f->blk[b];
    Ins *c = &f->ins[bb->arg];
    u32 n[2], st[2], cr[2], rt[2], s, v;
    int sc;
    switch (c->op) {
    case OP_EQ: sc = -3; break;
    case OP_NE: sc = 2; break;
    case OP_SLT: case OP_SLE: sc = 3; break;
    case OP_SGT: case OP_SGE: sc = 2; break;
    case OP_ULT: sc = 5; break;
    case OP_UGT: sc = 3; break;
    case OP_ULE: case OP_UGE: sc = 0; break;
    default: sc = -2;
    }
    for (s = 0; s < 2; s++) {
        u32 t = bb->succ[s], hops = 0, calls = 0;
        while (f->blk[t].flag == 1 && f->blk[t].term == TERM_JMP && !f->blk[t].first && hops++ < 4)
            t = f->blk[t].succ[0];
        n[s] = st[s] = 0;
        for (v = f->blk[t].first; v; v = f->ins[v].next) {
            n[s]++;
            calls += f->ins[v].op == OP_CALL;
            st[s] |= f->ins[v].op == OP_STORE;
        }
        rt[s] = f->blk[t].term == TERM_RET;
        cr[s] = calls && rt[s];
    }
    /* the smaller side, the one that stores nothing, the one that does not call and return */
    if (n[0] != n[1])
        sc += n[0] < n[1] ? 2 : -2;
    if (st[0] != st[1])
        sc += st[0] ? -2 : 2;
    if (cr[0] != cr[1])
        sc += cr[0] ? -4 : 4;
    if (rt[0] != rt[1])
        sc += rt[0] ? -1 : 1;
    sc += 8;
    return sc < 1 ? 1 : sc > 15 ? 15 : (u32)sc;
}

/* ---- frequencies without a profile ----
   Blocks are visited in reverse postorder, each passing its frequency on to
   its successors; an edge to a block not later in that order closes a loop,
   whose header is taken to run LOOP_TIMES as often as it is entered. */
#define LOOP_TIMES 8

/* The innermost loop each block is in, by its header (lp, 0: none), and the loop around each header (lpar): a
   loop is a block that an edge from a block not before it in the order (pos) comes back to, with the blocks
   that reach that edge's source without passing the header. Headers are taken in the order, so a loop inside
   another is found after it and its blocks end up with the inner header. */
static void find_loops(const u32 *pos, u32 *lp, u32 *lpar)
{
    u32 *stack = (u32 *)xmalloc((size_t)f->nblk * 2 * sizeof(u32)), *mark = stack + f->nblk;
    u32 k, s, sp;
    memset(lp, 0, f->nblk * sizeof(u32));
    memset(lpar, 0, f->nblk * sizeof(u32));
    memset(mark, 0, f->nblk * sizeof(u32));
    for (k = 0; k < nlayout; k++) {
        u32 h = layout[k];
        Block *hb = &f->blk[h];
        sp = 0;
        for (s = 0; s < hb->npreds; s++) {
            u32 p = hb->preds[s];
            if (f->blk[p].flag == 2 && pos[p] >= k && mark[p] != h) {
                mark[p] = h;
                stack[sp++] = p;
            }
        }
        if (!sp)
            continue;
        lpar[h] = lp[h];
        while (sp) {
            u32 x = stack[--sp];
            Block *xb = &f->blk[x];
            lp[x] = h;
            if (x == h)
                continue;
            for (s = 0; s < xb->npreds; s++) {
                u32 p = xb->preds[s];
                /* (only blocks after the header: an entry into the middle of the loop does not pull in the code before it) */
                if (f->blk[p].flag == 2 && mark[p] != h && pos[p] >= k) {
                    mark[p] = h;
                    stack[sp++] = p;
                }
            }
        }
        lp[h] = h;
    }
    free(stack);
}

static int in_loop(const u32 *lp, const u32 *lpar, u32 b, u32 h)
{
    u32 x = lp[b], n = 0;
    while (x && x != h && n++ < 64)
        x = lpar[x];
    return x == h;
}

static int opt_noloopx = -1; /* MCC_NOLOOPX: a branch out of the middle of a loop is guessed like any other */
static int opt_noifin = -1;  /* MCC_NOIFIN: an if's body is guessed like any other block */
static u32 ifin_p = 10;      /* (its chance, of 16) */

static void estimate_freq(int ifin)
{
    u32 *fr = (u32 *)xmalloc((size_t)f->nblk * 4 * sizeof(u32)), *pos = fr + f->nblk, *lp = pos + f->nblk, *lpar = lp + f->nblk;
    u32 k, s;
    if (opt_noloopx < 0)
        opt_noloopx = getenv("MCC_NOLOOPX") != 0;
    if (opt_noifin < 0) {
        opt_noifin = getenv("MCC_NOIFIN") != 0;
        if (getenv("MCC_IFINP"))
            ifin_p = (u32)atoi(getenv("MCC_IFINP"));
    }
    memset(fr, 0, f->nblk * sizeof(u32));
    for (k = 0; k < nlayout; k++)
        pos[layout[k]] = k;
    if (!opt_noloopx)
        find_loops(pos, lp, lpar);
    fr[1] = 1024;
    for (k = 0; k < nlayout; k++) {
        u32 b = layout[k], x = fr[b], p0;
        Block *bb = &f->blk[b];
        int header = 0, back0, back1;
        for (s = 0; s < bb->npreds; s++)
            if (pos[bb->preds[s]] >= k)
                header = 1;
        if (header)
            x = x > 0x4000000 ? x : x * LOOP_TIMES;
        if (!x)
            x = 1;
        fr[b] = x;
        if (bb->term == TERM_JMP) {
            if (pos[bb->succ[0]] > k)
                fr[bb->succ[0]] += x;
        } else if (bb->term == TERM_BR) {
            back0 = pos[bb->succ[0]] <= k;
            back1 = pos[bb->succ[1]] <= k;
            if (back0 && back1)
                continue;
            if (back0 || back1) {
                /* the way out of a loop */
                fr[bb->succ[back0 ? 1 : 0]] += x / LOOP_TIMES;
                continue;
            }
            p0 = branch_chance(b); /* of 16 */
            if (!opt_noloopx && lp[b]) {
                /* One way stays in the loop and the other leaves it (a break, or the return of a check that
                   failed: a decoder's "if (!get (...)) return ERR;" once per symbol): the loop runs LOOP_TIMES
                   on, and a way that ends the function at once is rarer still. Guessed by shape, the small block
                   that returns looked the likelier side, the loop's body went out of line behind jumps and its
                   values lost their registers to the error paths (frequencies are also the allocator's weights). */
                int in0 = in_loop(lp, lpar, bb->succ[0], lp[b]), in1 = in_loop(lp, lpar, bb->succ[1], lp[b]);
                if (in0 != in1) {
                    u32 o = bb->succ[in0 ? 1 : 0], hops = 0, px;
                    while (f->blk[o].term == TERM_JMP && !f->blk[o].first && !f->blk[o].phis && hops++ < 4)
                        o = f->blk[o].succ[0];
                    px = f->blk[o].term == TERM_RET ? LOOP_TIMES * 4 : LOOP_TIMES;
                    fr[bb->succ[in0 ? 1 : 0]] += x / px;
                    fr[bb->succ[in0 ? 0 : 1]] += x - x / px;
                    continue;
                }
            }
            if (!opt_noifin && ifin) {
                /* One way is entered from here alone and the other is where other code comes together too: an if
                   with its body, or a path with a shared way out. The body is guessed the likelier side unless it
                   only returns, so that it stays in line: out of line it costs a jump there and a jump back each
                   time it runs, in line nothing when it runs and a taken branch when it does not. Guessed by shape
                   (the side that stores, the larger side: unlikely) the bodies of "if (0 <= x && x < n) out[x] = ..."
                   went behind the function (ufsm's warp_w4_ref: 3.7 of its 15 G branches were such jumps). */
                u32 e[2], q;
                for (q = 0; q < 2; q++) {
                    u32 t = bb->succ[q];
                    e[q] = f->blk[t].npreds;
                    if (e[q] == 1 && f->blk[t].term == TERM_JMP && !f->blk[t].first && !f->blk[t].phis)
                        e[q] = f->blk[f->blk[t].succ[0]].npreds > 1 ? 2 : 1; /* (an edge's own block) */
                }
                if (e[0] == 1 && e[1] > 1 && f->blk[bb->succ[0]].term != TERM_RET && p0 < ifin_p)
                    p0 = ifin_p;
                if (e[1] == 1 && e[0] > 1 && f->blk[bb->succ[1]].term != TERM_RET && p0 > 16 - ifin_p)
                    p0 = 16 - ifin_p;
            }
            fr[bb->succ[0]] += (u32)((u64)x * p0 / 16);
            fr[bb->succ[1]] += (u32)((u64)x * (16 - p0) / 16);
        }
    }
    for (k = 0; k < nlayout; k++)
        f->blk[layout[k]].freq = fr[layout[k]] + 2; /* never "known not to run" */
    free(fr);
}

/* Of the folded sum v of a base and an index: the base, as addr_of takes it. */
static u32 idx_base(u32 v)
{
    u32 x = f->ins[v].a, y = f->ins[v].b;
    if (fused[x] == FUSE_SKIP)
        return y;
    if (fused[y] != FUSE_SKIP && f->ins[x].op != OP_SLOT && f->ins[x].op != OP_ADD &&
        (f->ins[y].op == OP_ADD || f->ins[y].op == OP_SLOT))
        return y;
    return x;
}

/* A comparison with an operand made where it is used (a constant, an address) other than a small constant on the
   right: as a leaf of a BR2 tree that operand would be put in its register only on the way to the leaf. */
static int br2_lazy(u32 v)
{
    Ins *i = &f->ins[v];
    u64 c;
    if (is_floating(i->a))
        return 1;
    if (!is_floating(i->b))
        return 0;
    return !(f->ins[i->b].op == OP_CONST && ir_is_const(f, i->b, &c) && (i64)c == (i64)(i32)c);
}

/* Is v a shift that an address can have as the scale of its index? */
static int is_scale(u32 v)
{
    u64 sh;
    return f->ins[v].op == OP_SHL && !fused[v] && f->ins[v].ty == IT_I64 && ir_is_const(f, f->ins[v].b, &sh) &&
           sh >= 1 && sh <= 3;
}

/* The comparisons at the leaves of v, a tree of op (OP_AND / OP_OR) each node and leaf used once, in the order they are
   evaluated, into lv; how many (0xffffffff if v is not such a tree). check: only count; else the inner nodes become FUSE_BR2. */
static int br2_nofirst = -1;
static u32 br2_leaves(u32 v, int op, u32 *lv, u32 n, int check, u32 blk)
{
    Ins *i = &f->ins[v];
    u32 k, o[2];
    if (n == 0xffffffffU)
        return n;
    if (br2_nofirst < 0)
        br2_nofirst = getenv("MCC_NOBR2FIRST") != 0;
    if (i->op == op && i->ty == IT_I32 && uses[v] == 1 && i->blk == blk && (!fused[v] || fused[v] == FUSE_BR2)) {
        if (!check)
            fused[v] = FUSE_BR2;
        o[0] = i->a;
        o[1] = i->b;
        for (k = 0; k < 2; k++) {
            n = br2_leaves(o[k], op, lv, n, check, blk);
            if (n == 0xffffffffU)
                return n;
        }
        return n;
    }
    /* a value in a register of its own (any value for an or, a truth value for an and): tested where the branch is.
       That is how an || chain's tests that a loop does not change, grouped by opt.c and taken out of it, cost one
       test and branch per iteration. */
    if (!is_compare(i->op) && i->ty == IT_I32 && i->op != OP_CONST && (!fused[v] || fused[v] == FUSE_ALIAS || fused[v] == FUSE_MOV) &&
        (op == OP_OR || ir_is_bool(f, v, 3)) && n < BR2_MAX) {
        lv[n] = v;
        return n + 1;
    }
    /* a leaf used elsewhere only as a condition (a later if on the same test): those set the flags again */
    /* (a constant left operand would be put in its register only on the way to this leaf: its later users would find
       it unset) */
    /* (sel_term puts such operands in their registers before the first branch, so every way through the block has
       them: "w <= 1e-7f || ph >= 63", eight times a voxel in ufsm's warp_phase_ref, was two setcc, two movzx and
       an or before its branch. MCC_NOBR2FIRST: such a comparison is no leaf) */
    if (!is_compare(i->op) || (br2_lazy(v) && br2_nofirst) || vuses[v] != 1 || (fused[v] && fused[v] != FUSE_CMP) || n >= BR2_MAX || i->blk != blk)
        return 0xffffffffU;
    lv[n] = v;
    return n + 1;
}

/* v is computed into a register of its own (not a load folded into its user, an address part, a condition) */
static int reg_value(u32 v)
{
    return !fused[v] || fused[v] == FUSE_ALIAS || fused[v] == FUSE_MOV;
}

/* v is a shift by 1, 2 or 3 of type ty that can be the scaled index of an lea */
static int lea_scale(u32 v, int ty)
{
    u64 sh;
    return f->ins[v].op == OP_SHL && !fused[v] && f->ins[v].ty == ty && ir_is_const(f, f->ins[v].b, &sh) && sh >= 1 && sh <= 3;
}

/* The later division in v's block with v's operands that gives the other half (quotient / remainder) of
   v's, or 0. first: only for a v that is not itself such a partner. */
static u32 div_pair(u32 v, int first)
{
    Ins *i = &f->ins[v];
    int sgn, rem;
    u32 u;
    if (i->op != OP_SDIV && i->op != OP_UDIV && i->op != OP_SREM && i->op != OP_UREM)
        return 0;
    if (fused[v] || (first && !uses[v]))
        return 0;
    sgn = i->op == OP_SDIV || i->op == OP_SREM;
    rem = i->op == OP_SREM || i->op == OP_UREM;
    for (u = i->next; u; u = f->ins[u].next) {
        Ins *x = &f->ins[u];
        if (x->a != i->a || x->b != i->b || x->ty != i->ty || !uses[u] || (fused[u] && fused[u] != FUSE_DIVR))
            continue;
        if (x->op == (sgn ? (rem ? OP_SDIV : OP_SREM) : (rem ? OP_UDIV : OP_UREM)))
            return u;
    }
    return 0;
}

static void prepare(void)
{
    u32 b, v, k, n;
    int profiled = 0;
    split_critical_edges();
    fn_avx = f->avx;
    for (v = 1; v < f->nins && !fn_avx; v++)
        if (f->ins[v].blk && (f->ins[v].op == OP_XI || f->ins[v].ty == IT_V256 || f->ins[v].ty == IT_V512))
            fn_avx = 1;
    fn_vex = fn_avx && !getenv("MCC_NOVEXSSE");
    vlegacy = 0;
    for (v = 1; v < f->nins && !vlegacy; v++) {
        Ins *i = &f->ins[v];
        if (i->blk && !avx_takes(v) &&
            ((i->ty == IT_V128 && i->op != OP_PARAM && i->op != OP_CALL && !(i->op == OP_SELECT && !is_vec(f->ins[i->a].ty))) ||
             i->op == OP_VSTORE || i->op == OP_VSUM))
            vlegacy = 1;
    }
    layout = (u32 *)xmalloc(f->nblk * sizeof(u32));
    blk_index = (u32 *)xmalloc(f->nblk * sizeof(u32));
    rpo_n = 0;
    rpo_visit(1);
    nlayout = rpo_n;
    for (k = 0; k < nlayout / 2; k++) {
        u32 t = layout[k];
        layout[k] = layout[nlayout - 1 - k];
        layout[nlayout - 1 - k] = t;
    }
    /* The guess that an if's body is likely is for the layout only: the allocator's spill weights come from the
       guess without it (with it, values of a dense loop's rarer arms outweighed the loop's own: ufsm test_zcache
       +14 G instructions). MCC_ONEFREQ: one guess for both. */
    if (!f->blk[1].freq && opt_level >= 3 && !opt_size) {
        u32 *sw = 0;
        if (!getenv("MCC_ONEFREQ")) {
            estimate_freq(0);
            sw = (u32 *)xmalloc((f->nblk + 1) * sizeof(u32));
            for (k = 0; k < f->nblk; k++)
                sw[k] = f->blk[k].freq;
        }
        estimate_freq(1);
        profile_layout();
        for (k = 0; sw && k < f->nblk; k++)
            f->blk[k].freq = sw[k];
        free(sw);
        profiled = 1;
    } else if (f->blk[1].freq > 1) {
        profile_layout();
        profiled = 1;
    }
    if (opt_norotkeep < 0)
        opt_norotkeep = getenv("MCC_NOROTKEEP") != 0;
    if (opt_norotkeep)
        profiled = 0;
    for (k = 0; k < nlayout; k++)
        blk_index[layout[k]] = k;
    /* Loop rotation: a loop header that only tests the condition moves below
       the block that jumps back to it, so each iteration has one branch. */
    for (k = 1; k < nlayout; k++) {
        Block *lb = &f->blk[layout[k]];
        u32 h, hk;
        if (lb->term != TERM_JMP)
            continue;
        h = lb->succ[0];
        hk = blk_index[h];
        if (hk == 0 || hk >= k || f->blk[h].term != TERM_BR || f->blk[h].flag == 3)
            continue;
        if (profiled && ((is_succ(h, layout[hk + 1]) && (k + 1 == nlayout || !is_succ(h, layout[k + 1]))) ||
                         (is_succ(layout[hk - 1], h) && COUNT(layout[hk - 1]) >= COUNT(layout[k])))) {
            /* the chains put h where it falls into one of its ways (or a block at least as busy falls into it):
               below lb it would need a jump of its own (a jump more for every character of bench's str) */
            continue;
        }
        f->blk[h].flag = 3; /* rotate each header once */
        for (n = hk; n < k; n++) {
            layout[n] = layout[n + 1];
            blk_index[layout[n]] = n;
        }
        layout[k] = h;
        blk_index[h] = k;
        if (opt_norotexit < 0)
            opt_norotexit = getenv("MCC_NOROTEXIT") != 0;
        if (!opt_norotexit && (k + 1 == nlayout || !is_succ(h, layout[k + 1]))) {
            /* h's ways are both jumps now: a way out that only h enters and that returns comes next, so the
               test is one branch back (fib's loop, once its second call is one: jl ret; jmp body) */
            u32 s, x = 0, xk;
            for (s = 0; s < 2; s++) {
                u32 c = f->blk[h].succ[s];
                if (c != h && f->blk[c].npreds == 1 && f->blk[c].term == TERM_RET && blk_index[c] < k)
                    x = c;
            }
            if (x) {
                xk = blk_index[x];
                for (n = xk; n < k; n++) {
                    layout[n] = layout[n + 1];
                    blk_index[layout[n]] = n;
                }
                layout[k] = x;
                blk_index[x] = k;
                k--; /* (h moved down one) */
            }
        }
    }

    uses = (u32 *)xmalloc(f->nins * sizeof(u32));
    vuses = (u32 *)xmalloc(f->nins * sizeof(u32));
    memset(vuses, 0, f->nins * sizeof(u32));
    fused = (u8 *)xmalloc(f->nins);
    cache_reg = (u32 *)xmalloc(f->nins * sizeof(u32));
    cache_blk = (u32 *)xmalloc(f->nins * sizeof(u32));
    memset(uses, 0, f->nins * sizeof(u32));
    memset(fused, 0, f->nins);
    memset(cache_blk, 0, f->nins * sizeof(u32));
    for (k = 0; k < nlayout; k++) {
        Block *bb = &f->blk[layout[k]];
        for (v = bb->phis; v; v = f->ins[v].next) {
            for (n = 0; n < f->ins[v].b; n++) {
                u32 x = f->xargs[f->ins[v].a + n];
                uses[x]++;
                vuses[x]++;
                fused[x] = FUSE_NOT;
            }
        }
        for (v = bb->first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            int sel = i->op == OP_SELECT;
            u32 *ops;
            IR_OPS(f, i, ops, n);
            if (i->op == OP_CALL) {
                uses[i->c]++;
                vuses[i->c]++;
                fused[i->c] = FUSE_NOT;
            }
            for (b = 0; b < n; b++) {
                u32 x = ops[b];
                uses[x]++;
                if (b || !sel) {
                    vuses[x]++;
                    fused[x] = FUSE_NOT; /* used as a value, not as a condition */
                }
            }
        }
        if (bb->arg) {
            uses[bb->arg]++;
            if (bb->term != TERM_BR) {
                vuses[bb->arg]++;
                fused[bb->arg] = FUSE_NOT;
            }
        }
    }
    /* a comparison used only as the condition of branches and selects is
       never made into a value: each of them sets the flags again */
    /* 32-bit values that meet in a phi or are chosen by a select have a clear upper half when all of them do (a
       loop's counter from 0 and its own sum; constants are loaded as 32 bits): at first every such phi is taken
       to, then those with an operand that does not are struck until none is left (MCC_NOCLEANPHI: none) */
    {
        static int off = -1;
        u8 *cl = (u8 *)xmalloc(f->nins);
        int again;
        if (off < 0)
            off = getenv("MCC_NOCLEANPHI") != 0;
#define CLEAN32(x) (cl[x] || f->ins[x].op == OP_CONST)
        for (v = 1; v < f->nins; v++) {
            int op = f->ins[v].op;
            cl[v] = (u8)(f->ins[v].ty == IT_I32 && (clean32(op) || (!off && (op == OP_PHI || op == OP_SELECT))));
        }
        do {
            again = 0;
            for (v = 1; v < f->nins && !off; v++) {
                Ins *i = &f->ins[v];
                u32 n;
                if (!cl[v])
                    continue;
                if (i->op == OP_PHI) {
                    for (n = 0; n < i->b && CLEAN32(f->xargs[i->a + n]) && f->ins[f->xargs[i->a + n]].ty == IT_I32; n++)
                        ;
                    if (n < i->b || !i->blk)
                        cl[v] = 0, again = 1;
                } else if (i->op == OP_SELECT) {
                    if (!CLEAN32(i->b) || !CLEAN32(i->c) || f->ins[i->b].ty != IT_I32 || f->ins[i->c].ty != IT_I32)
                        cl[v] = 0, again = 1;
                }
            }
        } while (again);
#undef CLEAN32
        for (v = 1; v < f->nins; v++) {
            int op = f->ins[v].op, cond = fused[v] != FUSE_NOT && uses[v];
            fused[v] = (u8)(cond && is_compare(op) ? FUSE_CMP : 0);
            /* a truncation leaves the low half where it is; so does extending
               what a 32-bit operation produced, since that cleared the upper half */
            if (uses[v] && f->ins[v].blk && (op == OP_TRUNC || (op == OP_ZEXT32 && cl[f->ins[v].a])))
                fused[v] = FUSE_ALIAS;
        }
        free(cl);
    }
    /* -ffp-contract with FMA: a product used only by a sum or difference is rounded with it, in one vfmadd */
    free(fma_sum);
    fma_sum = 0;
    if ((f->fp & FP_CONTRACT) && opt_x64_fma) {
        fma_sum = (u8 *)xmalloc(f->nins);
        memset(fma_sum, 0, f->nins);
    }
    for (k = 0; (f->fp & FP_CONTRACT) && opt_x64_fma && k < nlayout; k++)
        for (v = f->blk[layout[k]].first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            u32 side;
            int vf = (i->ty == IT_V128 || i->ty == IT_V256 || i->ty == IT_V512) && (i->mem == M_F32 || i->mem == M_F64);
            if ((i->op != OP_FADD && i->op != OP_FSUB) || (i->ty != IT_F32 && i->ty != IT_F64 && !vf))
                continue;
            /* (vector lanes too: a vectorised loop rounds a * b + c as its scalar remainder and the same loop left scalar do,
               once; 2026-11-15 ufsm sample.c: write_x's vectorised noise row and write_x_ct's scalar gather of the same
               ia * v + ib + isg * n differed in an fp16 ulp, test_gpu_input 411 cases) */
            for (side = 0; side < 2; side++) {
                u32 u = side ? i->b : i->a;
                Ins *p = &f->ins[u];
                if (p->op == OP_FMUL && p->ty == i->ty && (!vf || p->mem == i->mem) && uses[u] == 1 && !fused[u] && p->blk && i->a != i->b) {
                    fused[u] = FUSE_FMA;
                    fma_sum[v] = 1;
                    break;
                }
            }
        }
    /* cache_reg doubles as a count of each value's uses as a memory address */
    memset(cache_reg, 0, f->nins * sizeof(u32));
    for (k = 0; k < nlayout; k++)
        for (v = f->blk[layout[k]].first; v; v = f->ins[v].next)
            if (f->ins[v].op == OP_LOAD || f->ins[v].op == OP_STORE)
                cache_reg[f->ins[v].a]++;
    for (k = 0; k < nlayout; k++) {
        Block *bb = &f->blk[layout[k]];
        i64 c;
        for (v = bb->first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            if (i->op == OP_SEXT32 && !fused[v] && f->ins[i->a].op == OP_LOAD && f->ins[i->a].mem == M_32 &&
                uses[i->a] == 1) {
                /* load it sign-extended */
                f->ins[i->a].flags |= 0x80;
                fused[v] = FUSE_ALIAS;
                continue;
            }
            if (i->op >= OP_SEXT8 && i->op <= OP_ZEXT16 && f->ins[i->a].op == OP_LOAD && uses[i->a] == 1 &&
                (i->ty == IT_I32 || i->op == OP_ZEXT8 || i->op == OP_ZEXT16)) {
                /* an extension of a narrow load: load with that extension */
                Ins *l = &f->ins[i->a];
                int want = i->op == OP_SEXT8 ? M_8S : i->op == OP_ZEXT8 ? M_8U : i->op == OP_SEXT16 ? M_16S : M_16U;
                if ((l->mem ^ want) == 1) {
                    l->mem = (u8)want;
                    fused[v] = FUSE_MOV;
                }
                continue;
            }
            if (i->op == OP_LOAD || i->op == OP_STORE) {
                Ins *a = &f->ins[i->a];
                if (a->op != OP_ADD || fused[i->a] || uses[i->a] != cache_reg[i->a])
                    continue; /* also used as a value */
                if (const_of(a->b, &c)) {
                    /* a constant offset folds into every access that uses it */
                    if (c > -0x40000000L && c < 0x40000000L)
                        fused[i->a] = FUSE_OFF;
                    continue;
                }
                if (!(f->ins[a->a].op == OP_SLOT && f->ins[a->b].op == OP_SLOT) && f->ins[a->a].op != OP_CONST) {
                    /* base + index, the index optionally scaled */
                    u32 y = a->b;
                    fused[i->a] = FUSE_IDX;
                    if (a->a == a->b)
                        continue;
                    if (!is_scale(y))
                        y = a->a;
                    if (is_scale(y))
                        cache_blk[y]++; /* here: in how many addresses the shift is the scale */
                }
            }
        }
    }
    /* a shift that is nothing but the scale of indexes is not computed */
    for (v = 1; v < f->nins; v++) {
        if (cache_blk[v] && cache_blk[v] == uses[v])
            fused[v] = FUSE_SKIP;
        cache_blk[v] = 0;
    }
    /* nor is "p + constant" that is nothing but the base of such addresses (and addresses itself): the
       constant goes into each of them, and p is what the loop keeps in a register */
    for (v = 1; v < f->nins; v++)
        if (fused[v] == FUSE_IDX) {
            u32 x = idx_base(v);
            if (f->ins[x].op == OP_ADD && !fused[x])
                cache_blk[x]++;
        }
    for (v = 1; v < f->nins; v++) {
        i64 kc;
        if (cache_blk[v] && f->ins[v].op == OP_ADD && !fused[v] && cache_blk[v] + cache_reg[v] == uses[v] &&
            const_of(f->ins[v].b, &kc) && kc > -0x40000000L && kc < 0x40000000L && f->ins[f->ins[v].a].op != OP_CONST)
            fused[v] = FUSE_OFF;
        cache_blk[v] = 0;
    }
    /* a branch on an and (or an or) of comparisons, each used there only: a branch per comparison, as
       && (||) would be, instead of setcc / movzx / and of each and a test of the result */
    for (k = 0; k < nlayout; k++) {
        Block *bb = &f->blk[layout[k]];
        u32 x = bb->arg, lv[BR2_MAX], nl;
        if (bb->term != TERM_BR || (f->ins[x].op != OP_AND && f->ins[x].op != OP_OR) || uses[x] != 1 || fused[x] ||
            f->ins[x].ty != IT_I32)
            continue;
        nl = br2_leaves(x, f->ins[x].op, lv, 0, 1, layout[k]);
        if (nl == 0xffffffffU || nl < 2)
            continue;
        {
            /* the comparisons are made at the end of the block: nothing after the first of them may write memory
               (a load folded into one would move past it) */
            u32 u, first = 0, bad = 0, folds = 0;
            /* (only a load that goes into its comparison moves: one read by something else too is made where it
               stands, into a register) */
            for (n = 0; n < nl; n++)
                if (is_compare(f->ins[lv[n]].op)) {
                    u32 oa = f->ins[lv[n]].a, ob = f->ins[lv[n]].b;
                    if ((f->ins[oa].op == OP_LOAD && uses[oa] == 1) || (f->ins[ob].op == OP_LOAD && uses[ob] == 1))
                        folds = 1;
                } else {
                    folds = 1;
                }
            for (u = bb->first; u && folds; u = f->ins[u].next) {
                int op = f->ins[u].op;
                for (n = 0; n < nl && !first; n++)
                    if (lv[n] == u)
                        first = u;
                if (first && (op == OP_STORE || op == OP_CALL || op == OP_MEMCPY || op == OP_MEMZERO || op == OP_VSTORE ||
                              op == OP_XI || op == OP_ASMOUT))
                    bad = 1;
            }
            if (bad)
                continue;
        }
        br2_leaves(x, f->ins[x].op, lv, 0, 0, layout[k]);
        for (n = 0; n < nl; n++)
            if (is_compare(f->ins[lv[n]].op))
                fused[lv[n]] = FUSE_CMP;
    }
    /* an and used once, to branch on whether it is zero, or by comparisons with zero that are
       themselves only conditions */
    for (k = 0; k < nlayout; k++) {
        Block *bb = &f->blk[layout[k]];
        u32 x = bb->arg;
        i64 c;
        if (bb->term == TERM_BR && f->ins[x].op == OP_AND && uses[x] == 1 && !fused[x])
            fused[x] = FUSE_TEST;
        for (v = bb->first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            if ((i->op == OP_EQ || i->op == OP_NE) && fused[v] == FUSE_CMP && f->ins[i->a].op == OP_AND &&
                uses[i->a] == 1 && !fused[i->a] && const_of(i->b, &c) && c == 0)
                fused[i->a] = FUSE_TEST;
        }
    }
    /* load, operation, store to the same place: one instruction on memory, where the store is */
    for (k = 0; k < nlayout; k++) {
        Block *bb = &f->blk[layout[k]];
        for (v = bb->first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v], *o, *l;
            u32 u, lv, other;
            i64 c;
            if (i->op != OP_STORE || uses[i->b] != 1 || fused[i->b] || mem_bytes[i->mem] == 2 || i->mem > M_64)
                continue;
            o = &f->ins[i->b];
            if (o->op != OP_ADD && o->op != OP_SUB && o->op != OP_AND && o->op != OP_OR && o->op != OP_XOR)
                continue;
            if ((o->ty == IT_I64) != (i->mem == M_64) || o->a == o->b)
                continue;
            lv = o->a;
            l = &f->ins[lv];
            if (!(l->op == OP_LOAD && l->a == i->a && uses[lv] == 1) && o->op != OP_SUB) {
                lv = o->b;
                l = &f->ins[lv];
            }
            if (l->op != OP_LOAD || l->a != i->a || uses[lv] != 1 || fused[lv] || (l->flags & 0x80) ||
                mem_bytes[l->mem] != mem_bytes[i->mem] || l->mem > M_64)
                continue;
            other = lv == o->a ? o->b : o->a;
            if (const_of(other, &c) && !fits32(c))
                continue;
            /* the load is earlier in this block, and nothing between writes memory */
            for (u = bb->first; u && u != lv && u != v; u = f->ins[u].next)
                ;
            if (u != lv)
                continue;
            for (u = l->next; u != v; u = f->ins[u].next) {
                int op = f->ins[u].op;
                if (op == OP_STORE || op == OP_CALL || op == OP_MEMCPY || op == OP_MEMZERO || op == OP_VSTORE)
                    break;
            }
            if (u != v)
                continue;
            fused[lv] = FUSE_LOAD;
            fused[i->b] = FUSE_RMW;
        }
    }
    /* A load used once, by an operation after it in its block that can take the operand from memory,
       with nothing between that may write memory, is left to that operation. A comparison here is
       one made where the block ends. */
    for (k = 0; k < nlayout; k++) {
        Block *bb = &f->blk[layout[k]];
        for (v = bb->first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            u32 u, usr = 0;
            int full, ok = 0;
            i64 c;
            if (i->op != OP_LOAD || uses[v] != 1 || fused[v] || (i->flags & 0x80))
                continue;
            full = (i->mem == M_32 && i->ty == IT_I32) || (i->mem == M_64 && i->ty == IT_I64) ||
                   (i->mem == M_F32 && i->ty == IT_F32) || (i->mem == M_F64 && i->ty == IT_F64);
            for (u = i->next; u; u = f->ins[u].next) {
                Ins *x = &f->ins[u];
                int op = x->op;
                if (op == OP_STORE || op == OP_CALL || op == OP_MEMCPY || op == OP_MEMZERO || op == OP_VSTORE)
                    break;
                if (op == OP_VSPLAT && x->a == v && !usr) {
                    /* a splat of it: a broadcast from memory (sel_avx), lanes of the scalar's own size */
                    if (full && avx_takes(u) && lane_bits(x->mem) == (int)mem_bytes[i->mem] * 8)
                        ok = 1;
                    break;
                }
                if (usr || (x->a != v && x->b != v) || x->a == x->b)
                    continue;
                if (op == OP_ADD || op == OP_SUB || op == OP_MUL || op == OP_AND || op == OP_OR || op == OP_XOR ||
                    (op >= OP_FADD && op <= OP_FDIV)) {
                    int commut = op != OP_SUB && op != OP_FSUB && op != OP_FDIV;
                    if (full && !fused[u] && !(fma_sum && fma_sum[u]) && x->ty == i->ty && (x->b == v || commut) &&
                        fused[x->a == v ? x->b : x->a] != FUSE_LOAD && /* one memory operand each */
                        !const_of(x->a == v ? x->b : x->a, &c))
                        ok = 1;
                    break;
                }
                if (op >= OP_EQ && op <= OP_UGE) {
                    if (fused[u] != FUSE_CMP || uses[u] != 1 || bb->arg != u || bb->term != TERM_BR ||
                        fused[x->a == v ? x->b : x->a] == FUSE_LOAD)
                        break;
                    if (full && !is_fp(i->ty)) {
                        if (!const_of(x->a, &c) && (!const_of(x->b, &c) || (fits32(c) && x->a == v)))
                            usr = u;
                    } else if ((op == OP_EQ || op == OP_NE) && x->a == v && const_of(x->b, &c) &&
                               ((i->mem == M_8U && c >= 0 && c <= 255) || (i->mem == M_8S && c >= -128 && c <= 127))) {
                        usr = u;
                    }
                    if (!usr)
                        break;
                }
            }
            if (!u && usr)
                ok = 1;
            if (!u && !usr && bb->arg == v && bb->term == TERM_BR && !is_fp(i->ty) &&
                (i->mem == M_8S || i->mem == M_8U || full))
                ok = 1;
            if (ok)
                fused[v] = FUSE_LOAD;
        }
    }
    /* a whole vector loaded for one vector instruction later in its block, nothing between that may write
       memory: that instruction's memory operand */
    for (k = 0; k < nlayout; k++) {
        Block *bb = &f->blk[layout[k]];
        for (v = bb->first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            u32 u;
            if (i->op != OP_LOAD || i->mem < M_V128 || uses[v] != 1 || fused[v])
                continue;
            for (u = i->next; u; u = f->ins[u].next) {
                Ins *x = &f->ins[u];
                int op = x->op;
                if (op == OP_STORE || op == OP_CALL || op == OP_MEMCPY || op == OP_MEMZERO || op == OP_VSTORE ||
                    (op == OP_XI && (x->flags & XI_EFFECT)))
                    break;
                if (vec_mem_operand(u) == v) {
                    fused[v] = FUSE_LOAD;
                    break;
                }
                if (refers(u, v))
                    break;
            }
        }
    }
    /* a + (b << 1..3), the shift used nowhere else, is one lea (x * 3, 5, 9 come out of the strength reduction as
       that); last, so that only an add no other fusion took (a read-modify-write store, an address) is looked at */
    for (k = 0; k < nlayout; k++)
        for (v = f->blk[layout[k]].first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            i64 c;
            u32 y;
            if (i->op != OP_ADD || fused[v] || (i->ty != IT_I32 && i->ty != IT_I64) || const_of(i->b, &c))
                continue;
            y = lea_scale(i->b, i->ty) && uses[i->b] == 1 ? i->b : lea_scale(i->a, i->ty) && uses[i->a] == 1 ? i->a : 0;
            if (y && reg_value(y == i->b ? i->a : i->b) && reg_value(f->ins[y].a))
                fused[y] = FUSE_SKIP;
        }
    /* BMI2: x & ((1 << n) - 1) is bzhi x, n (a bit reader's "low n bits": one instruction for five).
       After the other fusions: an and that is a test or done in memory stays one. A count the
       shift is not defined for (n >= the width) is the only place they differ. MCC_NOBZHI: off */
    for (k = 0; opt_x64_bmi2 && !getenv("MCC_NOBZHI") && k < nlayout; k++)
        for (v = f->blk[layout[k]].first; v; v = f->ins[v].next) {
            Ins *i = &f->ins[v];
            u32 side;
            if (i->op != OP_AND || fused[v] || (i->ty != IT_I32 && i->ty != IT_I64))
                continue;
            for (side = 0; side < 2; side++) {
                u32 mk = side ? i->b : i->a, sh;
                Ins *mi = &f->ins[mk];
                i64 c1;
                if (mi->op != OP_ADD || mi->ty != i->ty || uses[mk] != 1 || fused[mk] || !mi->blk || !const_of(mi->b, &c1) || c1 != -1)
                    continue;
                sh = mi->a;
                if (f->ins[sh].op != OP_SHL || f->ins[sh].ty != i->ty || uses[sh] != 1 || fused[sh] || !f->ins[sh].blk ||
                    !const_of(f->ins[sh].a, &c1) || c1 != 1 || const_of(f->ins[sh].b, &c1) || i->a == i->b)
                    continue;
                {
                    /* the word and the count are read from registers here: a load that was to be the and's memory
                       operand is one of its own again */
                    u32 x = side ? i->a : i->b, n = f->ins[sh].b;
                    if ((fused[n] && fused[n] != FUSE_ALIAS) || (fused[x] && fused[x] != FUSE_ALIAS && fused[x] != FUSE_LOAD))
                        continue;
                    if (fused[x] == FUSE_LOAD)
                        fused[x] = 0;
                }
                fused[mk] = fused[sh] = FUSE_BZHI;
                break;
            }
        }
    /* x / y and x % y in one block: one div gives both (i / sy, i % sy of the index -> coordinates idiom) */
    for (k = 0; k < nlayout; k++)
        for (v = f->blk[layout[k]].first; v; v = f->ins[v].next)
            if (div_pair(v, 1))
                fused[div_pair(v, 0)] = FUSE_DIVR;
    memset(cache_reg, 0, f->nins * sizeof(u32));
}

static void select_all(void)
{
    u32 k, v, n = 0, np = f->nparams;
    Addr a;
    MIns *m;

    mf.n = 0;
    mf.nblk = 0;
    mf.nvreg = 0;
    outargs = 0;
    has_calls = uses_args = uses_fp = uses_alloca = 0;
    asm_saved = 0;
    free(alink);
    alink = 0;
    /* one virtual register per IR value */
    if (mf.capvreg < f->nins) {
        mf.capvreg = f->nins * 2;
        mf.vclass = (u8 *)xrealloc(mf.vclass, mf.capvreg);
    }
    for (v = 0; v < f->nins; v++)
        mf.vclass[v] = (u8)cls_of(f->ins[v].ty);
    mf.nvreg = f->nins;
    if (mf.capblk < nlayout) {
        mf.capblk = nlayout * 2;
        mf.blk = (MBlock *)xrealloc(mf.blk, mf.capblk * sizeof(MBlock));
    }
    mf.nblk = nlayout;

    args_reserve(np + 1);
    for (k = 0; k < np; k++) {
        int ty = f->param_ty[k];
        a_size[k] = 8 | (ty & PT_A16 ? 0x80000000U : 0);
        a_kind[k] = (u8)(ty & (PT_BLK | PT_PAD) ? AK_BLK : is_xmm(ty) ? AK_FP : AK_INT);
    }
    ret_slot = sret_slot = va_slot = NOSLOT;
    if (f->has_sret > 1) {
        ret_slot = ir_new_slot(f, 16, 8);
        a_kind[0] = AK_SKIP;
    } else if (f->has_sret == 1) {
        sret_slot = ir_new_slot(f, 8, 8);
    }
    named_stack = abi_assign(np, 0);
    /* abi_assign rounds up to 16; the unnamed arguments follow the last named one */
    {
        u32 top = 0;
        for (k = 0; k < np; k++)
            if (a_loc[k] != LOC_NONE && (a_loc[k] & LOC_STACK) && (a_loc[k] & ~LOC_STACK) + 8 > top)
                top = (a_loc[k] & ~LOC_STACK) + 8;
        named_stack = top;
    }
    if (f->variadic) {
        for (v = 1; v < f->nins; v++)
            if (f->ins[v].op == OP_VASTART && f->ins[v].blk) {
                va_slot = ir_new_slot(f, 176, 16);
                break;
            }
    }

    for (k = 0; k < nlayout; k++) {
        u32 b = layout[k];
        Block *bb = &f->blk[b];
        MBlock *mb = &mf.blk[k];
        mb->first = mf.n;
        mb->freq = bb->freq;
        /* constants and addresses already in registers stay usable in a
           block entered only from the block just before it, unless that one ended in an and / or of comparisons
           (FUSE_BR2): its later comparisons materialised theirs after the branches out of it, which this block
           may be one of */
        if (!(k > 0 && bb->npreds == 1 && bb->preds[0] == layout[k - 1] &&
              !(f->blk[layout[k - 1]].term == TERM_BR && fused[f->blk[layout[k - 1]].arg] == FUSE_BR2)))
            cur_blk = b;
        if (k == 0) {
            if (va_slot != NOSLOT) {
                m = emit(X_VASAVE, 0, NOREG, NOREG, NOREG);
                m->sym = va_slot;
                m->pmask = BIT(RAX) | BIT(RDI) | BIT(RSI) | BIT(RDX) | BIT(RCX) | BIT(R8) | BIT(R9) | ((u64)0xff << XMM0);
            }
            if (sret_slot != NOSLOT) {
                slot_addr(&a, sret_slot, 0);
                emit_store(RDI, &a, M_64);
            }
            /* incoming arguments: registers first, then stack */
            for (v = bb->first; v; v = f->ins[v].next) {
                Ins *i = &f->ins[v];
                if (i->op != OP_PARAM)
                    continue;
                if (i->a == 0 && f->has_sret > 1) {
                    m = emit(X_SLOTADDR, 1, VREG0 + v, NOREG, NOREG);
                    m->sym = ret_slot;
                } else if (!(a_loc[i->a] & LOC_STACK)) {
                    emit(X_MOV, 1, VREG0 + v, a_loc[i->a], NOREG);
                }
            }
            for (v = bb->first; v; v = f->ins[v].next) {
                Ins *i = &f->ins[v];
                if (i->op != OP_PARAM || (i->a == 0 && f->has_sret > 1) || !(a_loc[i->a] & LOC_STACK))
                    continue;
                uses_args = 1;
                if (f->param_ty[i->a] & PT_BLK) {
                    m = emit(X_SLOTADDR, 1, VREG0 + v, NOREG, NOREG);
                    m->sym = ARGSLOT;
                    m->imm = a_loc[i->a] & ~LOC_STACK;
                } else {
                    slot_addr(&a, ARGSLOT, a_loc[i->a] & ~LOC_STACK);
                    emit_load(VREG0 + v, &a, ty_mem(i->ty));
                }
            }
        }
        for (v = bb->first; v; v = f->ins[v].next) {
            if (f->ins[v].loc)
                sel_loc = f->ins[v].loc;
            sel_ins(v);
        }
        sel_term(b, k + 1 < nlayout ? layout[k + 1] : 0);
        mb->n = mf.n - mb->first;
        mb->nsucc = bb->term == TERM_BR ? 2 : bb->term == TERM_JMP ? 1 : 0;
        for (n = 0; n < mb->nsucc; n++)
            mb->succ[n] = blk_index[bb->succ[n]];
    }
}

/* ---- encoding ---- */

/* a jump to a block: written with a 32-bit displacement, shortened afterwards (relax) */
enum { FK_JMP, FK_JCC, FK_JCC_PAIR /* one of two for one condition */, FK_JCC_JP /* behind a jp over it */ };
typedef struct Fixup {
    u32 off;    /* of the 32-bit displacement */
    u32 target; /* layout index */
    u8 kind;
    u8 state;   /* 0 as written, 1 short, 2 gone */
} Fixup;

static Buf *text;
static Fixup *fixups;
static u32 nfixups, capfixups;
static u32 spill_base, frame_size;
static u64 saved_regs;
static int has_frame;
/* The frame addressed from rsp (no push rbp / mov rbp, rsp / leave): rbp is one more callee-saved register for the
   allocator. rsp then stays where the prologue left it, frame_size below where rbp would have been, so every
   [rbp + d] of the frame becomes [rsp + frame_size + d] and the layout is unchanged. Not with alloca / VLAs or
   __builtin_frame_address (rsp moves, or rbp is asked for), nor around inline assembly. MCC_NOFPO: always rbp. */
static int fpo;
static int opt_nofpo = -1;
int opt_keep_fp; /* -fno-omit-frame-pointer: every function sets up rbp, so that a stack can be walked at any instruction */
/* A slot aligned above 16 (an __m256 local, _Alignas(64)): the prologue aligns rsp to realign (push rbp / mov rbp, rsp /
   sub rsp, frame_size / and rsp, -realign) and the spills and slots are addressed from rsp, frame_size below an aligned
   top that is at or below rbp; the saved registers and the incoming arguments stay at rbp. 0: no realignment. Not with
   alloca / VLAs (rsp moves): their slots stay 16-aligned. */
static u32 realign;
/* -g: line table rows (offsets in the section, locations) and frame events of the function being encoded */
static u32 *row_off, *row_loc, nrow, caprow;
static DwCfi *cfi;
static u32 ncfi, capcfi;

static u32 *moff, capmoff; /* -g: where each machine instruction starts (moff[mf.n]: where the last ends) */

static void cfi_event(int op, u32 reg, u32 n)
{
    if (!opt_debug)
        return;
    if (ncfi == capcfi) {
        capcfi = capcfi ? capcfi * 2 : 16;
        cfi = (DwCfi *)xrealloc(cfi, capcfi * sizeof(DwCfi));
    }
    cfi[ncfi].off = (u32)text->len;
    cfi[ncfi].op = (u8)op;
    cfi[ncfi].reg = (u8)reg;
    cfi[ncfi].n = (u8)n;
    cfi[ncfi].v = n;
    ncfi++;
}

static void row_add(u32 loc)
{
    if (nrow == caprow) {
        caprow = caprow ? caprow * 2 : 256;
        row_off = (u32 *)xrealloc(row_off, caprow * sizeof(u32));
        row_loc = (u32 *)xrealloc(row_loc, caprow * sizeof(u32));
    }
    row_off[nrow] = (u32)text->len;
    row_loc[nrow] = loc;
    nrow++;
}


typedef struct EA {
    u32 base, idx; /* registers or NOREG */
    u32 scale;     /* log2 */
    i64 disp;
    u32 sym;       /* NOSLOT, or the symbol this is relative to (and no registers) */
    int force32;   /* a 32-bit displacement whatever its value */
    int fs;        /* in the thread's segment */
    int rel;       /* with sym: the relocation, when not R_X64_PC32 (the symbol's slot: R_X64_GOTPCREL, R_X64_GOTTPOFF) */
} EA;

static void b1(u32 v)
{
    buf_u8(text, v & 0xff);
}

static void b4(u32 v)
{
    buf_u32(text, v);
}

/* ---- EVEX: the encodings that name xmm16-xmm31 ----
   An SSE or AVX instruction on one of those registers is written as its AVX-512 twin: the same opcode, map and
   prefix under an EVEX prefix. evex_form says whether there is such a twin that does the same thing (0: none; then
   x16_mark keeps the instruction's registers below xmm16), which W it wants, where the legacy two-operand form's
   destination goes as a source, and what an 8-bit displacement counts in. The twins of vandps and the like are
   AVX-512DQ, those of the byte and word instructions AVX-512BW, and all at 128 and 256 bits are AVX-512VL: the
   three opt_x64_xmm16 asks for. Not here: the comparisons that make a vector mask and the blends by one, the
   horizontal adds, sign, test and movmsk instructions, vperm2f128 (EVEX has other instructions, or none), and the
   VEX gathers. */
#define EV_OK 1
#define EV_W1 2    /* EVEX.W set (else clear) */
#define EV_WG 4    /* W as the instruction has it (the operand size: vmovd / vmovq, vcvtsi2ss, vpsrlvd / q, FMA) */
#define EV_NDS 8   /* the legacy form's destination is also its first source: vvvv */
#define EV_NDSR 16 /* ... between registers only (movss, movsd) */
#define EV_NDD 32  /* a legacy shift by an immediate: the register shifted is r/m and vvvv */
#define EV_FV 64   /* disp8 counts vectors (16 or 32 bytes) */
#define EV_T1 128  /* disp8 counts scalars: 4 bytes, 8 with W */

static u32 evex_form(u32 map, u32 pp, u32 opc)
{
    u32 pd = pp == 1 ? EV_W1 : 0;  /* packed: ps | pd by the 66 prefix */
    u32 sd = pp == 3 ? EV_W1 : 0;  /* scalar: ss (f3) | sd (f2) */
    if (map == 1) {
        switch (opc) {
        case 0x10: case 0x11: /* movups movupd movss movsd */
            return pp < 2 ? EV_OK | pd | EV_FV : EV_OK | sd | EV_T1 | EV_NDSR;
        case 0x12: /* movhlps / movlps; movsldup; movddup */
            return pp == 0 ? EV_OK | EV_NDS : pp == 2 ? EV_OK : pp == 3 ? EV_OK | EV_W1 : 0;
        case 0x16: /* movlhps / movhps; movshdup */
            return pp == 0 ? EV_OK | EV_NDS : pp == 2 ? EV_OK : 0;
        case 0x14: case 0x15: case 0xc6: /* unpcklps unpckhps shufps (pd) */
        case 0x54: case 0x55: case 0x56: case 0x57: /* andps andnps orps xorps (pd) */
            return pp < 2 ? EV_OK | pd | EV_NDS | EV_FV : 0;
        case 0x28: case 0x29: /* movaps movapd */
            return pp < 2 ? EV_OK | pd | EV_FV : 0;
        case 0x2a: /* cvtsi2ss cvtsi2sd */
            return pp >= 2 ? EV_OK | EV_WG | EV_NDS | EV_T1 : 0;
        case 0x2c: case 0x2d: /* cvttss2si cvtss2si (sd) */
            return pp >= 2 ? EV_OK | EV_WG : 0;
        case 0x2e: case 0x2f: /* ucomiss comiss (sd) */
            return pp < 2 ? EV_OK | pd | EV_T1 : 0;
        case 0x51: /* sqrt */
            return pp < 2 ? EV_OK | pd | EV_FV : EV_OK | sd | EV_NDS | EV_T1;
        case 0x58: case 0x59: case 0x5c: case 0x5d: case 0x5e: case 0x5f: /* add mul sub min div max */
            return pp < 2 ? EV_OK | pd | EV_NDS | EV_FV : EV_OK | sd | EV_NDS | EV_T1;
        case 0x5a: /* cvtps2pd cvtpd2ps cvtss2sd cvtsd2ss */
            return pp == 0 ? EV_OK : pp == 1 ? EV_OK | EV_W1 | EV_FV : EV_OK | sd | EV_NDS | EV_T1;
        case 0x5b: /* cvtdq2ps cvtps2dq cvttps2dq */
            return pp < 3 ? EV_OK | EV_FV : 0;
        case 0xe6: /* cvttpd2dq cvtdq2pd cvtpd2dq */
            return pp == 1 ? EV_OK | EV_W1 | EV_FV : pp == 2 ? EV_OK : pp == 3 ? EV_OK | EV_W1 | EV_FV : 0;
        case 0x6f: case 0x7f: /* movdqa movdqu (vmovdqa32, vmovdqu32) */
            return pp == 1 || pp == 2 ? EV_OK | EV_FV : 0;
        case 0x70: /* pshufd pshufhw pshuflw */
            return pp ? EV_OK | EV_FV : 0;
        case 0x7e: /* movd / movq to a general register or memory; movq xmm, xmm / m64 */
            return pp == 1 ? EV_OK | EV_WG | EV_T1 : pp == 2 ? EV_OK | EV_W1 | EV_T1 : 0;
        }
        if (pp != 1)
            return 0;
        switch (opc) {
        case 0x60: case 0x61: case 0x62: case 0x63: case 0x67: case 0x68: case 0x69: case 0x6a: case 0x6b:
            return EV_OK | EV_NDS | EV_FV; /* punpckl bw wd dq, packsswb, packuswb, punpckh bw wd dq, packssdw */
        case 0x6c: case 0x6d: /* punpcklqdq punpckhqdq */
            return EV_OK | EV_W1 | EV_NDS | EV_FV;
        case 0x6e: /* movd / movq from a general register or memory */
            return EV_OK | EV_WG | EV_T1;
        case 0x71: case 0x72: /* shifts of words and doublewords by an immediate */
            return EV_OK | EV_NDD;
        case 0x73: /* ... of quadwords, and of the register by bytes */
            return EV_OK | EV_W1 | EV_NDD;
        case 0xc4: /* pinsrw */
            return EV_OK | EV_NDS;
        case 0xc5: /* pextrw */
            return EV_OK;
        case 0xd1: case 0xd2: case 0xe1: case 0xe2: case 0xf1: case 0xf2: /* psrlw psrld psraw psrad psllw pslld by a register */
            return EV_OK | EV_NDS;
        case 0xd3: case 0xf3: /* psrlq psllq */
            return EV_OK | EV_W1 | EV_NDS;
        case 0xd4: case 0xf4: case 0xfb: /* paddq pmuludq psubq */
            return EV_OK | EV_W1 | EV_NDS | EV_FV;
        case 0xd6: /* movq to memory */
            return EV_OK | EV_W1 | EV_T1;
        case 0xdb: case 0xdf: case 0xeb: case 0xef: /* pand pandn por pxor (vpandd ...; with W the q forms: the same bits) */
            return EV_OK | EV_WG | EV_NDS | EV_FV;
        case 0xd5: case 0xd8: case 0xd9: case 0xda: case 0xdc: case 0xdd: case 0xde: /* pmullw psubus pminub paddus pmaxub */
        case 0xe0: case 0xe3: case 0xe4: case 0xe5: case 0xe8: case 0xe9: case 0xea: /* pavg pmulhuw pmulhw psubs pminsw */
        case 0xec: case 0xed: case 0xee: case 0xf5: case 0xf6:                       /* padds pmaxsw pmaddwd psadbw */
        case 0xf8: case 0xf9: case 0xfa: case 0xfc: case 0xfd: case 0xfe:            /* psub b w d, padd b w d */
            return EV_OK | EV_NDS | EV_FV;
        }
        return 0;
    }
    if (pp != 1)
        return 0;
    if (map == 2) {
        if ((opc >= 0x98 && opc <= 0x9f) || (opc >= 0xa8 && opc <= 0xaf) || (opc >= 0xb8 && opc <= 0xbf))
            return EV_OK | EV_WG | EV_NDS | (opc & 1 ? EV_T1 : EV_FV); /* FMA: packed, scalar */
        switch (opc) {
        case 0x00: case 0x04: case 0x0b: case 0x0c: case 0x16: case 0x2b: case 0x36: /* pshufb pmaddubsw pmulhrsw vpermilps */
        case 0x38: case 0x39: case 0x3a: case 0x3b: case 0x3c: case 0x3d: case 0x3e: /* vpermps packusdw vpermd, pmin / pmax */
        case 0x3f: case 0x40: case 0x46:                                             /* pmulld vpsravd */
            return EV_OK | EV_NDS | EV_FV;
        case 0x0d: case 0x28: /* vpermilpd pmuldq */
            return EV_OK | EV_W1 | EV_NDS | EV_FV;
        case 0x45: case 0x47: /* vpsrlvd / q, vpsllvd / q */
            return EV_OK | EV_WG | EV_NDS | EV_FV;
        case 0x1c: case 0x1d: case 0x1e: /* pabs b w d */
            return EV_OK | EV_FV;
        case 0x13: /* vcvtph2ps */
        case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x25: /* pmovsx */
        case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35: /* pmovzx */
        case 0x78: case 0x79: /* vpbroadcastb / w */
            return EV_OK;
        case 0x18: case 0x58: /* vbroadcastss vpbroadcastd */
            return EV_OK | EV_T1;
        case 0x19: case 0x59: /* vbroadcastsd vpbroadcastq */
            return EV_OK | EV_W1 | EV_T1;
        }
        return 0;
    }
    if (map == 3) {
        switch (opc) {
        case 0x00: case 0x01: case 0x05: case 0x09: /* vpermq vpermpd vpermilpd, roundpd (vrndscalepd) */
            return EV_OK | EV_W1 | EV_FV;
        case 0x04: case 0x08: /* vpermilps, roundps (vrndscaleps) */
            return EV_OK | EV_FV;
        case 0x0a: /* roundss (vrndscaless) */
            return EV_OK | EV_NDS | EV_T1;
        case 0x0b: /* roundsd */
            return EV_OK | EV_W1 | EV_NDS | EV_T1;
        case 0x0f: /* palignr */
            return EV_OK | EV_NDS | EV_FV;
        case 0x14: case 0x17: case 0x19: case 0x1d: case 0x39: /* pextrb extractps vextractf128 vcvtps2ph vextracti128 */
            return EV_OK;                                      /* (the extracts as vextractf32x4, vextracti32x4) */
        case 0x16: /* pextrd / q */
            return EV_OK | EV_WG;
        case 0x18: case 0x20: case 0x38: /* vinsertf128 pinsrb vinserti128 (vinsertf32x4, vinserti32x4) */
            return EV_OK | EV_NDS;
        case 0x22: /* pinsrd / q */
            return EV_OK | EV_WG | EV_NDS;
        case 0x25: /* vpternlogd / q: EVEX only */
            return EV_OK | EV_WG | EV_NDS | EV_FV;
        }
    }
    return 0;
}

static u32 disp8n; /* mem_tail: what an 8-bit displacement counts in (EVEX); 0: bytes */

/* The EVEX prefix and the opcode. reg and vvvv are registers or NOREG (reg may be a /digit); base is the r/m register
   when idx is NOREG and it is an xmm register, else the memory operand's base, idx its index. */
static void evex_put(u32 map, u32 pp, u32 w, u32 ll, u32 opc, u32 reg, u32 vvvv, u32 idx, u32 base, u32 aaa)
{
    u32 r = reg == NOREG ? 0 : reg & 31, v = vvvv == NOREG ? 0 : vvvv & 31, b = base == NOREG ? 0 : base & 31;
    u32 x = idx == NOREG ? b >> 4 : idx >> 3 & 1;
    if (XHI(idx))
        die("internal: x86-64: xmm16-xmm31 as an index in %s", f->name);
    b1(0x62);
    b1(((r >> 3 & 1) ^ 1) << 7 | (x ^ 1) << 6 | ((b >> 3 & 1) ^ 1) << 5 | ((r >> 4) ^ 1) << 4 | map);
    b1(w << 7 | (~v & 15) << 3 | 4 | pp);
    b1(ll << 5 | ((v >> 4) ^ 1) << 3 | aaa);
    b1(opc);
}

/* An instruction written with legacy prefixes, on xmm16-xmm31: its EVEX twin. Returns the unit of disp8. */
static u32 legacy_evex(u32 op, int w, u32 reg, u32 idx, u32 base, int mem)
{
    u32 map = op & O_3A ? 3 : op & O_38 ? 2 : 1, pre = op >> 16 & 0xff;
    u32 pp = pre == 0x66 ? 1 : pre == 0xf3 ? 2 : pre == 0xf2 ? 3 : 0;
    u32 fm = (op & O_0F) && !(op & (O_B8R | O_B8M)) ? evex_form(map, pp, op & 0xff) : 0, ew, vv = NOREG;
    if (!fm || ((fm & EV_NDD) && mem))
        die("internal: x86-64: xmm16-xmm31 in an instruction with no EVEX form (%lx) in %s", (unsigned long)op, f->name);
    ew = fm & EV_WG ? (u32)(w != 0) : fm & EV_W1 ? 1 : 0;
    if ((fm & EV_NDS) || ((fm & EV_NDSR) && !mem))
        vv = reg;
    if (fm & EV_NDD)
        vv = base;
    evex_put(map, pp, ew, 0, op & 0xff, reg, vv, idx, base, 0);
    return fm & EV_T1 ? (ew ? 8 : 4) : fm & EV_FV ? 16 : 0;
}

/* The SSE instructions the code generator writes that have a VEX form but no EVEX one (evex_form knows the rest):
   the comparisons into a vector, the masks into a general register, ptest, the stores of halves. */
static u32 vex_only_form(u32 map, u32 pp, u32 opc)
{
    if (map == 1) {
        if (opc == 0xc2)
            return EV_OK | EV_NDS; /* cmpps cmppd cmpss cmpsd */
        if (opc == 0x50 || opc == 0x13 || opc == 0x17 || opc == 0x2b)
            return pp < 2 ? EV_OK : 0; /* movmskps / pd, movlps / movhps to memory, movntps */
        if (pp == 1 && ((opc >= 0x64 && opc <= 0x66) || (opc >= 0x74 && opc <= 0x76)))
            return EV_OK | EV_NDS; /* pcmpgt b w d, pcmpeq b w d */
        if (pp == 1 && (opc == 0xd7 || opc == 0xe7))
            return EV_OK; /* pmovmskb, movntdq */
        return 0;
    }
    if (map == 2 && pp == 1) {
        if (opc == 0x29 || opc == 0x37)
            return EV_OK | EV_NDS; /* pcmpeqq pcmpgtq */
        if (opc == 0x17)
            return EV_OK; /* ptest */
    }
    return 0;
}

static void vex_prefix(u32 enc, u32 reg, u32 vvvv, u32 idx, u32 base);
/* fn_vex: the function is VEX code (fn_avx), and what is written as legacy SSE gets its VEX encoding too, so no
   instruction leaves the upper halves of the ymm registers as they were (a legacy SSE instruction among VEX ones waits
   for them, or pays a state transition, by the processor). MCC_NOVEXSSE: not */

/* op (an SSE instruction as op_rr / op_mem take it) in its VEX encoding: the prefix and opcode; 0 if it has none
   (a general-register instruction, the blends by xmm0) and nothing is written. The legacy form's destination is the
   first source where the VEX form has one (vvvv), so the 128-bit result is the same and the bits above are zero. */
static int legacy_vex(u32 op, int w, u32 reg, u32 idx, u32 base, int mem)
{
    u32 map = op & O_3A ? 3 : op & O_38 ? 2 : 1, pre = op >> 16 & 0xff;
    u32 pp = pre == 0x66 ? 1 : pre == 0xf3 ? 2 : pre == 0xf2 ? 3 : 0, fm, vv = NOREG;
    if (!(op & O_0F) || (op & (O_B8R | O_B8M)))
        return 0;
    fm = evex_form(map, pp, op & 0xff);
    if (map == 3 && (op & 0xff) == 0x25)
        fm = 0;
    if (!fm)
        fm = vex_only_form(map, pp, op & 0xff);
    if (!fm || ((fm & EV_NDD) && mem))
        return 0;
    if ((fm & EV_NDS) || ((fm & EV_NDSR) && !mem))
        vv = reg;
    if (fm & EV_NDD)
        vv = base;
    if (map == 1 && (op & 0xff) == 0x11 && pp >= 2 && !mem)
        vv = base; /* movss / movsd in the storing direction: the register written is the r/m */
    vex_prefix(VE(op & 0xff, map, pp, (fm & EV_WG) && w), reg, vv, idx, base);
    return 1;
}

/* A memory operand after an EVEX prefix: disp8 in units of n bytes, or (n 0: not known) no disp8 at all. */
static void mem_tail(u32 reg, const EA *ea, u32 immbytes);

static void evex_tail(u32 n, u32 reg, const EA *ea, u32 immbytes)
{
    EA e = *ea;
    if (!n && e.sym == NOSLOT && e.base != NOREG && (e.disp != 0 || (e.base & 7) == 5))
        e.force32 = 1;
    disp8n = n;
    mem_tail(reg, &e, immbytes);
    disp8n = 0;
}

static void op_prefix(u32 op, int w, u32 reg, u32 idx, u32 base)
{
    u32 rex = 0;
    if (op >> 16 & 0xff)
        b1(op >> 16);
    if (w)
        rex |= 8;
    if (reg != NOREG && (reg & 8))
        rex |= 4;
    if (idx != NOREG && (idx & 8))
        rex |= 2;
    if (base != NOREG && (base & 8))
        rex |= 1;
    if ((op & O_B8R) && reg >= 4 && reg < 8)
        rex |= 0x40;
    if ((op & O_B8M) && base >= 4 && base < 8)
        rex |= 0x40;
    if (rex)
        b1(0x40 | rex);
    if (op & O_0F)
        b1(0x0f);
    if (op & O_38)
        b1(0x38);
    if (op & O_3A)
        b1(0x3a);
    b1(op);
}

/* register direct; for a /digit instruction reg is the digit */
static void op_rr(u32 op, int w, u32 reg, u32 rm)
{
    if (XHI(reg) || XHI(rm))
        legacy_evex(op, w, reg, NOREG, rm, 0);
    else if (!fn_vex || !legacy_vex(op, w, reg, NOREG, rm, 0))
        op_prefix(op, w, reg, NOREG, rm);
    b1(0xc0 | (reg & 7) << 3 | (rm & 7));
}

/* immbytes: how many bytes of immediate follow the operand */
static void op_mem(u32 op, int w, u32 reg, const EA *ea, u32 immbytes)
{
    if (ea->fs)
        b1(opt_windows ? 0x65 : 0x64);
    if (XHI(reg)) {
        u32 n = ea->sym != NOSLOT ? legacy_evex(op, w, reg, NOREG, NOREG, 1) : legacy_evex(op, w, reg, ea->idx, ea->base, 1);
        evex_tail(n, reg, ea, immbytes);
        return;
    }
    if (fn_vex && (ea->sym != NOSLOT ? legacy_vex(op, w, reg, NOREG, NOREG, 1) : legacy_vex(op, w, reg, ea->idx, ea->base, 1)))
        ;
    else if (ea->sym != NOSLOT)
        op_prefix(op, w, reg, NOREG, NOREG);
    else
        op_prefix(op, w, reg, ea->idx, ea->base);
    mem_tail(reg, ea, immbytes);
}

/* The VEX prefix and opcode of enc (x86i.h); vvvv NOREG: not used. reg, idx and base give the R, X and B bits. */
static void vex_prefix(u32 enc, u32 reg, u32 vvvv, u32 idx, u32 base)
{
    u32 R = reg != NOREG && (reg & 8), X = idx != NOREG && (idx & 8), B = base != NOREG && (base & 8);
    u32 vv = vvvv == NOREG ? 0 : vvvv & 15, last = (u32)XE_L(enc) << 2 | (u32)XE_PP(enc);
    if (XE_MAP(enc) == 1 && !XE_W(enc) && !X && !B) {
        b1(0xc5);
        b1((R ? 0 : 0x80) | (~vv & 15) << 3 | last);
    } else {
        b1(0xc4);
        b1((R ? 0 : 0x80) | (X ? 0 : 0x40) | (B ? 0 : 0x20) | (u32)XE_MAP(enc));
        b1((u32)XE_W(enc) << 7 | (~vv & 15) << 3 | last);
    }
    b1(XE_OPC(enc));
}

/* The EVEX prefix and opcode of enc: one with Z (512 bits, W as it says, k1 if it says), or the twin of a VEX
   instruction that has xmm16-xmm31 among its registers. Returns the unit of disp8 (0: not known). */
static u32 evex_prefix(u32 enc, u32 reg, u32 vvvv, u32 idx, u32 base)
{
    u32 w = XE_W(enc), ll = 2, n = 0, aaa = 0;
    if (XE_Z(enc)) {
        aaa = (u32)XE_K1(enc);
    } else {
        u32 fm = evex_form(XE_MAP(enc), XE_PP(enc), XE_OPC(enc));
        if (!fm)
            die("internal: x86-64: xmm16-xmm31 in a VEX instruction with no EVEX form (%lx) in %s", (unsigned long)enc, f->name);
        if (!(fm & EV_WG))
            w = fm & EV_W1 ? 1 : 0;
        ll = (u32)XE_L(enc);
        n = fm & EV_FV ? (u32)16 << ll : fm & EV_T1 ? (w ? 8 : 4) : 0;
    }
    evex_put(XE_MAP(enc), XE_PP(enc), w, ll, XE_OPC(enc), reg, vvvv, idx, base, aaa);
    return n;
}

static void vex_rr(u32 enc, u32 reg, u32 vvvv, u32 rm)
{
    if (XE_Z(enc) || XHI(reg) || XHI(vvvv) || XHI(rm))
        evex_prefix(enc, reg, vvvv, NOREG, rm);
    else
        vex_prefix(enc, reg, vvvv, NOREG, rm);
    b1(0xc0 | (reg & 7) << 3 | (rm & 7));
}

static void vex_mem(u32 enc, u32 reg, u32 vvvv, const EA *ea, u32 immbytes)
{
    if (ea->fs)
        b1(opt_windows ? 0x65 : 0x64);
    if (XE_Z(enc) || XHI(reg) || XHI(vvvv)) {
        u32 n = ea->sym != NOSLOT ? evex_prefix(enc, reg, vvvv, NOREG, NOREG) : evex_prefix(enc, reg, vvvv, ea->idx, ea->base);
        evex_tail(n, reg, ea, immbytes);
        return;
    }
    if (ea->sym == NOSLOT && XHI(ea->idx))
        die("internal: x86-64: xmm16-xmm31 as an index in %s", f->name);
    if (ea->sym != NOSLOT)
        vex_prefix(enc, reg, vvvv, NOREG, NOREG);
    else
        vex_prefix(enc, reg, vvvv, ea->idx, ea->base);
    mem_tail(reg, ea, immbytes);
}

/* the ModRM byte and what follows it */
static void mem_tail(u32 reg, const EA *ea, u32 immbytes)
{
    u32 r = (reg & 7) << 3, mod;
    if (ea->sym != NOSLOT) {
        b1(r | 5);
        obj_add_reloc(obj, arm64_text_sec, (u32)text->len, ea->rel ? ea->rel : R_X64_PC32, ea->sym, ea->disp - 4 - (i64)immbytes);
        b4(0);
        return;
    }
    if (ea->base == NOREG) { /* [idx * scale + disp32] (SIB base 101 with mod 00: no base); without an index, [disp32] */
        b1(r | 4);
        b1(ea->idx == NOREG ? 0x25 : ea->scale << 6 | (ea->idx & 7) << 3 | 5);
        b4((u32)ea->disp);
        return;
    }
    mod = ea->force32 ? 2 : ea->disp == 0 && (ea->base & 7) != 5 ? 0 : ea->disp >= -128 && ea->disp <= 127 ? 1 : 2;
    if (disp8n && !ea->force32 && mod) {
        /* EVEX: the byte is multiplied by the operand's size */
        i64 q = ea->disp / (i64)disp8n;
        mod = q * (i64)disp8n == ea->disp && q >= -128 && q <= 127 ? 1 : 2;
        if (mod == 1) {
            if (ea->idx != NOREG || (ea->base & 7) == 4) {
                b1(1 << 6 | r | 4);
                b1(ea->scale << 6 | (ea->idx == NOREG ? 4 : ea->idx & 7) << 3 | (ea->base & 7));
            } else {
                b1(1 << 6 | r | (ea->base & 7));
            }
            b1((u32)q);
            return;
        }
    }
    if (ea->idx != NOREG || (ea->base & 7) == 4) {
        b1(mod << 6 | r | 4);
        b1(ea->scale << 6 | (ea->idx == NOREG ? 4 : ea->idx & 7) << 3 | (ea->base & 7));
    } else {
        b1(mod << 6 | r | (ea->base & 7));
    }
    if (mod == 1)
        b1((u32)ea->disp);
    else if (mod == 2)
        b4((u32)ea->disp);
}

static void ea_base(EA *ea, u32 base, i64 disp)
{
    ea->base = base;
    ea->idx = NOREG;
    ea->scale = 0;
    ea->disp = disp;
    ea->sym = NOSLOT;
    ea->force32 = ea->fs = 0;
    ea->rel = 0;
}

static void ea_frame(EA *ea, i64 disp)
{
    if (fpo)
        ea_base(ea, RSP, disp + (i64)frame_size);
    else
        ea_base(ea, RBP, disp);
}

static u32 *spill_off; /* per spill slot: its distance below rbp */

/* [rbp + disp] of the frame, or the same place from rsp */
static void ea_frame(EA *ea, i64 disp);

/* a spill or a slot: [rbp + disp], or with realign the same distance below the aligned top, rsp + frame_size */
static void ea_local(EA *ea, i64 disp)
{
    if (realign)
        ea_base(ea, RSP, disp + (i64)frame_size);
    else
        ea_frame(ea, disp);
}

static void ea_spill(EA *ea, u32 loc)
{
    ea_local(ea, -(i64)spill_off[loc - SPILL0]);
}

/* the width of the vector in register r, 16 or 32 bytes; 0 for anything else */
static int vw_of(u32 r)
{
    u8 c;
    if (r == NOREG || r < VREG0)
        return 0;
    c = mf.vclass[r - VREG0];
    return (c & 32) ? 64 : (c & 8) ? 32 : c & VC_V128 ? 16 : 0;
}

static int is_xreg(u32 r)
{
    return r != NOREG && (r < VREG0 ? r >= XMM0 : (mf.vclass[r - VREG0] & 1));
}

static u32 loc_of(u32 r)
{
    return r == NOREG || r < VREG0 ? r : mf.loc[r - VREG0];
}

static int is_spill(u32 l)
{
    return l != NOREG && l >= SPILL0;
}

/* whole registers */
static void mov_rr(u32 d, u32 s)
{
    if (d == s)
        return;
    if (d >= XMM0)
        op_rr(O_0F | 0x28, 0, d, s); /* movaps */
    else
        op_rr(0x89, 1, s, d);
}

static void load_reg(u32 d, const EA *ea)
{
    if (d >= XMM0)
        op_mem(O_F2 | O_0F | 0x10, 0, d, ea, 0); /* movsd */
    else
        op_mem(0x8b, 1, d, ea, 0);
}

static void store_reg(u32 s, const EA *ea)
{
    if (s >= XMM0)
        op_mem(O_F2 | O_0F | 0x11, 0, s, ea, 0);
    else
        op_mem(0x89, 1, s, ea, 0);
}

/* the same for a register holding a vector of vw bytes (0: as above) */
static void load_regw(u32 d, const EA *ea, int vw)
{
    if (vw)
        vex_mem(0x110 | (vw == 64 ? VE_Z : vw == 32 ? 0x2000u : 0), d, NOREG, ea, 0); /* vmovups */
    else
        load_reg(d, ea);
}

static void store_regw(u32 s, const EA *ea, int vw)
{
    if (vw)
        vex_mem(0x111 | (vw == 64 ? VE_Z : vw == 32 ? 0x2000u : 0), s, NOREG, ea, 0);
    else
        store_reg(s, ea);
}

static void vmov_rr(u32 d, u32 s, int vw)
{
    if (d != s)
        vex_rr(0x128 | (vw == 64 ? VE_Z : vw == 32 ? 0x2000u : 0), d, NOREG, s); /* vmovaps */
}

/* The spill slot the instruction before stored last, from which register, and where the current instruction's code
   begins: a use of that slot before this instruction has emitted anything finds the value still in the register
   (an instruction whose result is spilled, then read by the next one: the store stays, the reload goes). */
static u32 sp_loc = NOREG, sp_reg, sp_end, ins_start;

static int spill_cached(u32 l, u32 scratch)
{
    return l == sp_loc && scratch == sp_reg && sp_end == ins_start && text->len == ins_start;
}

/* The register that holds r: its own, or the scratch register after a load from its spill slot. */
static u32 use(u32 r, u32 scratch)
{
    u32 l = loc_of(r);
    EA ea;
    if (!is_spill(l))
        return l;
    if (spill_cached(l, scratch))
        return scratch;
    if (l == sp_loc && sp_end == ins_start && text->len == ins_start && sp_reg != scratch && sp_reg < XMM0 && scratch < XMM0) {
        /* just stored from the other scratch register: a copy of that, not a load of what is on its way to memory */
        op_rr(0x89, 1, sp_reg, scratch);
        return scratch;
    }
    ea_spill(&ea, l);
    load_regw(scratch, &ea, vw_of(r));
    return scratch;
}

/* use() with a scratch register of r's own kind: k = 0, 1, 2 for the first, second, third source */
static u32 xuse(u32 r, int k)
{
    if (r == NOREG)
        return NOREG;
    if (is_xreg(r))
        return use(r, k == 0 ? FSCR0 : k == 1 ? FSCR1 : FSCR2);
    if (k == 2)
        die("internal: x86-64: three general register sources");
    return use(r, k == 0 ? SCR0 : SCR1);
}

/* The register to compute r in, and what follows the computation. */
static u32 dst(u32 r, u32 scratch)
{
    u32 l = loc_of(r);
    return l == NOREG || is_spill(l) ? scratch : l;
}

static void fin(u32 r, u32 reg)
{
    u32 l = loc_of(r);
    EA ea;
    if (is_spill(l)) {
        ea_spill(&ea, l);
        store_regw(reg, &ea, vw_of(r));
        sp_loc = l;
        sp_reg = reg;
        sp_end = (u32)text->len;
    }
}

static u32 xdst(u32 r)
{
    return dst(r, is_xreg(r) ? FSCR0 : SCR0);
}

/* op reg, r/m where the second operand is the location l */
static void op_loc(u32 op, int w, u32 reg, u32 l)
{
    EA ea;
    if (is_spill(l)) {
        ea_spill(&ea, l);
        op_mem(op, w, reg, &ea, 0);
    } else {
        op_rr(op, w, reg, l);
    }
}

/* dr = the vector of vw bytes at location l */
static void mov_locw(u32 dr, u32 l, int vw)
{
    EA ea;
    if (!vw) {
        if (is_spill(l)) {
            ea_spill(&ea, l);
            load_reg(dr, &ea);
        } else {
            mov_rr(dr, l);
        }
    } else if (is_spill(l)) {
        ea_spill(&ea, l);
        load_regw(dr, &ea, vw);
    } else {
        vmov_rr(dr, l, vw);
    }
}

/* dr = the value at location l, all of it */
static void mov_loc(u32 dr, u32 l)
{
    EA ea;
    if (is_spill(l) && l == sp_loc && sp_end == ins_start && text->len == ins_start && sp_reg < XMM0 && dr < XMM0) {
        mov_rr(dr, sp_reg); /* (just stored from that register, see use()) */
    } else if (is_spill(l)) {
        ea_spill(&ea, l);
        load_reg(dr, &ea);
    } else {
        mov_rr(dr, l);
    }
}

static void mov_ri(u32 d, u64 v, int w)
{
    if (!w)
        v &= 0xffffffffUL;
    if (v == 0) {
        op_rr(0x31, 0, d, d); /* xor: the flags are never live where a constant is made */
    } else if (v <= 0xffffffffUL) {
        op_prefix(0xb8 | (d & 7), 0, NOREG, NOREG, d);
        b4((u32)v);
    } else if ((i64)v >= -0x7fffffffL - 1 && (i64)v < 0) {
        op_rr(0xc7, 1, 0, d);
        b4((u32)v);
    } else {
        op_prefix(0xb8 | (d & 7), 1, NOREG, NOREG, d);
        b4((u32)v);
        b4((u32)(v >> 32));
    }
}

/* op r/m, imm with the 8-bit form where it fits; alu is the /digit */
static void alu_ri(u32 alu, int w, u32 d, i64 imm)
{
    if (imm >= -128 && imm <= 127) {
        op_rr(0x83, w, alu, d);
        b1((u32)imm);
    } else {
        op_rr(0x81, w, alu, d);
        b4((u32)imm);
    }
}

static void add_fixup(u32 target, int kind)
{
    if (nfixups == capfixups) {
        capfixups = capfixups ? capfixups * 2 : 256;
        fixups = (Fixup *)xrealloc(fixups, capfixups * sizeof(Fixup));
    }
    fixups[nfixups].off = (u32)text->len;
    fixups[nfixups].target = target;
    fixups[nfixups].kind = (u8)kind;
    fixups[nfixups].state = 0;
    nfixups++;
    b4(0);
}

/* short forward jumps inside one instruction's code */
static u32 jf_at[4], jf_n;

static void jf(u32 opcode)
{
    b1(opcode);
    jf_at[jf_n++] = (u32)text->len;
    b1(0);
}

/* jump ahead if cc holds */
static void jf_cc(int cc)
{
    if (cc == CC_FNE) {
        jf(0x70 | CC_NE);
        jf(0x70 | CC_P);
    } else if (cc == CC_FEQ) {
        b1(0x70 | CC_P); /* over the next jump */
        b1(2);
        jf(0x70 | CC_E);
    } else {
        jf(0x70 | (u32)cc);
    }
}

static void jf_here(void)
{
    while (jf_n) {
        u32 at = jf_at[--jf_n];
        text->p[at] = (u8)(text->len - at - 1);
    }
}

static void prologue(void)
{
    u32 k, n = 0;
    EA ea;
    if (!has_frame)
        return;
    if (fpo) {
        /* the 8 bytes where rbp would have been pushed stay: the same layout and alignment */
        alu_ri(5, 1, RSP, (i64)frame_size + 8);
        cfi_event(CFI_SUBSP, 0, frame_size + 16);
    } else {
        b1(0x55);              /* push rbp */
        cfi_event(CFI_PUSHFP, 0, 0);
        op_rr(0x89, 1, RSP, RBP); /* mov rbp, rsp */
        cfi_event(CFI_SETFP, 0, 0);
        if (frame_size)
            alu_ri(5, 1, RSP, frame_size);
        if (realign)
            alu_ri(4, 1, RSP, -(i64)realign); /* and rsp, -realign */
    }
    for (k = 0; k < 16; k++)
        if (saved_regs >> k & 1) {
            ea_frame(&ea, -(i64)(8 * ++n));
            store_reg(k, &ea);
            cfi_event(CFI_SAVE, k, 2 + n); /* rbp - 8n is the frame's address - 16 - 8n */
        }
}

static void epilogue(void)
{
    u32 k, n = 0;
    EA ea;
    if (has_frame) {
        for (k = 0; k < 16; k++)
            if (saved_regs >> k & 1) {
                ea_frame(&ea, -(i64)(8 * ++n));
                load_reg(k, &ea);
            }
        if (fpo)
            alu_ri(0, 1, RSP, (i64)frame_size + 8); /* add rsp */
        else
            b1(0xc9); /* leave */
        cfi_event(CFI_EPI, 0, 0);
    }
    b1(0xc3);
    if (has_frame)
        cfi_event(CFI_RESTORE, 0, 0); /* code after the return is in the frame again */
}

/* The memory operand of a load or store whose base and index are s1 and s2 of the instruction given
   (already in registers b and x, or NOREG). */
static void mem_ea(const MIns *i, u32 b, u32 x, i64 disp, EA *ea)
{
    ea_base(ea, b, disp);
    ea->idx = x;
    ea->scale = XF_SCALE(i->flags);
    if (i->flags & XF_SLOT) {
        ea->base = fpo || (realign && i->sym != ARGSLOT) ? RSP : RBP;
        if (ea->base == RSP)
            ea->disp += frame_size;
        if (i->sym == ARGSLOT)
            ea->disp += 16;
        else
            ea->disp += f->slots[i->sym].off;
    } else if (i->flags & XF_SYM) {
        ea->base = NOREG;
        ea->sym = i->sym;
    }
}

/* d = a op b for a two-address instruction "op r, r/m"; sub: it is a subtraction, else the operands commute */
/* The register an and / or / xor just wrote, its width, and where that instruction ends: a test of that register
   against itself right there finds the flags already as it would leave them (MCC_NOZFREUSE: tested anyway). */
static u32 zf_reg, zf_end = 0xffffffffU;
static int zf_w, zf_off = -1;

static void bin_int(MIns *i, u32 opc, int sub)
{
    u32 dl = loc_of(i->d), al = loc_of(i->s0), bl = loc_of(i->s1), dr = dst(i->d, SCR0);
    if (bl == dr && al != dr) {
        if (sub) {
            op_rr(0xf7, i->w, 3, dr); /* neg, then add the other */
            op_loc(0x03, i->w, dr, al);
            fin(i->d, dr);
            return;
        }
        bl = al;
        al = dr;
    }
    if (al != dr)
        mov_loc(dr, al);
    op_loc(opc, i->w, dr, bl);
    fin(i->d, dr);
    if ((opc == 0x23 || opc == 0x0b || opc == 0x33) && !is_spill(dl)) {
        zf_reg = dr;
        zf_w = i->w;
        zf_end = (u32)text->len;
    }
}

static void bin_fp(MIns *i, u32 opc, int commut)
{
    u32 al = loc_of(i->s0), bl = loc_of(i->s1), dr = dst(i->d, FSCR0);
    u32 op = (i->w ? O_F2 : O_F3) | O_0F | opc;
    if (vex3) {
        /* AVX: d = a op b in one instruction, whichever registers they are in (no copy of a first) */
        u32 enc = opc | 1u << 8 | (i->w ? 3u : 2u) << 10;
        EA ea;
        if (is_spill(al) && commut && !is_spill(bl)) {
            u32 t = al;
            al = bl;
            bl = t;
        }
        if (is_spill(al)) {
            u32 t = bl == dr ? FSCR1 : dr;
            mov_loc(t, al);
            al = t;
        }
        if (is_spill(bl)) {
            ea_spill(&ea, bl);
            vex_mem(enc, dr, al, &ea, 0);
        } else {
            vex_rr(enc, dr, al, bl);
        }
        fin(i->d, dr);
        return;
    }
    if (bl == dr && al != dr) {
        if (commut) {
            bl = al;
            al = dr;
        } else {
            mov_rr(FSCR1, bl);
            bl = FSCR1;
        }
    }
    if (al != dr)
        mov_loc(dr, al);
    op_loc(op, 0, dr, bl);
    fin(i->d, dr);
}

/* The address ea, of a base and an index (the index in SCR0), goes to SCR1: SCR0 is free again. */
static void ea_join(EA *ea)
{
    EA t;
    ea_base(&t, ea->base, 0);
    t.idx = ea->idx;
    t.scale = ea->scale;
    op_mem(0x8d, 1, SCR1, &t, 0);
    ea->base = SCR1;
    ea->idx = NOREG;
    ea->scale = 0;
}

/* d = s0 op [s1 + s2 * scale + imm] for "op r, r/m" */
static void bin_mem(MIns *i, u32 opc, int fp)
{
    u32 al = loc_of(i->s0), b, x, dr;
    EA ea;
    b = i->s1 == NOREG ? NOREG : use(i->s1, SCR1);
    x = i->s2 == NOREG ? NOREG : use(i->s2, SCR0);
    mem_ea(i, b, x, i->imm, &ea);
    if (fp) {
        dr = dst(i->d, FSCR0);
        if (vex3) {
            if (is_spill(al)) {
                mov_loc(dr, al);
                al = dr;
            }
            vex_mem(opc | 1u << 8 | (i->w ? 3u : 2u) << 10, dr, al, &ea, 0);
            fin(i->d, dr);
            return;
        }
        if (al != dr)
            mov_loc(dr, al);
        op_mem((i->w ? O_F2 : O_F3) | O_0F | opc, 0, dr, &ea, 0);
        fin(i->d, dr);
        return;
    }
    dr = dst(i->d, SCR0);
    if (dr == SCR0 && x == SCR0)
        ea_join(&ea);
    if (al != dr && (dr == ea.base || dr == ea.idx)) {
        /* the result's register is part of the address: the memory operand goes there first */
        op_mem(0x8b, i->w, dr, &ea, 0);
        if (opc == 0x2b) {
            op_rr(0xf7, i->w, 3, dr); /* neg, then add the other */
            opc = 0x03;
        }
        op_loc(opc, i->w, dr, al);
        fin(i->d, dr);
        return;
    }
    if (al != dr)
        mov_loc(dr, al);
    op_mem(opc, i->w, dr, &ea, 0);
    fin(i->d, dr);
}

static void asm_emit(MIns *i);

/* the register of vector register r, which is never spilled */
static u32 vloc(u32 r)
{
    u32 l = loc_of(r);
    if (l == NOREG || is_spill(l))
        die("internal: x86-64: a vector value was not given a register in %s", f->name);
    return l;
}

/* op reg, rm [, imm8] for a code as X_VBIN keeps it */
static void vop_rr(i64 code, u32 reg, u32 rm)
{
    op_rr((u32)code, 0, reg, rm);
    if (code >> 40 & 1)
        b1((u32)(code >> 32) & 0xff);
}

static void vop_ri(u32 code, u32 reg, u32 rm, u32 imm8)
{
    op_rr(code, 0, reg, rm);
    b1(imm8);
}

/* the scalar d (general or xmm register, maybe spilled) = the low lane of the xmm register x; gp: a general register */
static void vsum_put(MIns *i, u32 x, int gp, int w)
{
    u32 l = loc_of(i->d), r;
    EA ea;
    if (!gp) {
        if (is_spill(l)) {
            ea_spill(&ea, l);
            store_reg(x, &ea);
        } else {
            mov_rr(l, x);
        }
        return;
    }
    r = is_spill(l) ? SCR0 : l;
    op_rr(O_66 | O_0F | 0x7e, w, x, r); /* movd / movq r, x */
    if (i->cc == M_16U && i->imm == 5)
        alu_ri(0, 0, r, 8 * 32768); /* the bias taken off each lane below */
    fin(i->d, r);
}

static void encode_vec(MIns *i)
{
    u32 dr, a, b, x;
    EA ea;
    switch (i->op) {
    case X_VBIN: {
        u32 al = vloc(i->s0), bl = vloc(i->s1);
        dr = vloc(i->d);
        if (bl == dr && al != dr) {
            if (i->w) {
                bl = al;
                al = dr;
            } else {
                mov_rr(FSCR1, bl);
                bl = FSCR1;
            }
        }
        mov_rr(dr, al);
        vop_rr(i->imm, dr, bl);
        return;
    }
    case X_VUN:
        vop_rr(i->imm, vloc(i->d), vloc(i->s0));
        return;
    case X_VSHI:
        dr = vloc(i->d);
        mov_rr(dr, vloc(i->s0));
        vop_ri((u32)i->imm, i->cc, dr, i->sym);
        return;
    case X_VSEL:
        /* (mask & s1) | (~mask & s2), put together in the scratch registers: d may be any of the three */
        a = vloc(i->s0);
        mov_rr(FSCR0, a);
        op_rr(O_66 | O_0F | 0xdb, 0, FSCR0, vloc(i->s1)); /* pand */
        mov_rr(FSCR1, a);
        op_rr(O_66 | O_0F | 0xdf, 0, FSCR1, vloc(i->s2)); /* pandn */
        op_rr(O_66 | O_0F | 0xeb, 0, FSCR0, FSCR1);       /* por */
        mov_rr(vloc(i->d), FSCR0);
        return;
    case X_VPAIR:
        dr = vloc(i->d);
        op_loc(O_66 | O_0F | 0x6e, 1, FSCR0, loc_of(i->s1)); /* movq */
        op_loc(O_66 | O_0F | 0x6e, 1, dr, loc_of(i->s0));
        op_rr(O_66 | O_0F | 0x6c, 0, dr, FSCR0); /* punpcklqdq */
        return;
    case X_VONES:
        dr = vloc(i->d);
        op_rr(O_66 | O_0F | (i->imm ? 0xef : 0x76), 0, dr, dr); /* pxor, pcmpeqd */
        return;
    case X_VSPLAT: {
        u32 sl = loc_of(i->s0);
        int k = i->cc;
        dr = vloc(i->d);
        if (i->w) {
            mov_loc(dr, sl);
            if (k == M_F32)
                vop_ri(O_0F | 0xc6, dr, dr, 0); /* shufps */
            else
                op_rr(O_66 | O_0F | 0x14, 0, dr, dr); /* unpcklpd */
            return;
        }
        op_loc(O_66 | O_0F | 0x6e, k == M_64, dr, sl); /* movd / movq */
        if (k == M_64) {
            op_rr(O_66 | O_0F | 0x6c, 0, dr, dr); /* punpcklqdq */
            return;
        }
        if (mem_bytes[k] == 1)
            op_rr(O_66 | O_0F | 0x60, 0, dr, dr); /* punpcklbw */
        if (mem_bytes[k] <= 2)
            op_rr(O_66 | O_0F | 0x61, 0, dr, dr); /* punpcklwd */
        vop_ri(O_66 | O_0F | 0x70, dr, dr, 0);     /* pshufd */
        return;
    }
    case X_VLD:
    case X_VST: {
        int ld = i->op == X_VLD;
        b = use(ld ? i->s0 : i->s1, SCR0);
        x = use(ld ? i->s1 : i->s2, SCR1);
        ea_base(&ea, b, 0);
        ea.idx = x;
        if ((x & 7) == 4 && x < 16) { /* rsp cannot be an index */
            ea.base = x;
            ea.idx = b;
        }
        if (!i->w) {
            op_mem(O_F3 | O_0F | (ld ? 0x6f : 0x7f), 0, ld ? vloc(i->d) : vloc(i->s0), &ea, 0); /* movdqu */
            return;
        }
        {
            int byte = mem_bytes[i->cc] == 1, sgn = i->cc == M_8S || i->cc == M_16S;
            if (!ld) {
                /* each lane's low bits, sign-extended so that the saturating packs keep them as they are */
                u32 t = FSCR0;
                mov_rr(t, vloc(i->s0));
                vop_ri(O_66 | O_0F | 0x72, 6, t, byte ? 24 : 16); /* pslld */
                vop_ri(O_66 | O_0F | 0x72, 4, t, byte ? 24 : 16); /* psrad */
                op_rr(O_66 | O_0F | 0x6b, 0, t, t);                /* packssdw */
                if (byte) {
                    op_rr(O_66 | O_0F | 0x63, 0, t, t); /* packsswb */
                    op_mem(O_66 | O_0F | 0x7e, 0, t, &ea, 0); /* movd */
                } else {
                    op_mem(O_66 | O_0F | 0xd6, 0, t, &ea, 0); /* movq */
                }
                return;
            }
            dr = vloc(i->d);
            if (opt_x64_sse41) {
                /* pmovzxbd pmovsxbd pmovzxwd pmovsxwd */
                op_mem(O_66 | O_0F | O_38 | (byte ? (sgn ? 0x21 : 0x31) : (sgn ? 0x23 : 0x33)), 0, dr, &ea, 0);
                return;
            }
            if (byte)
                op_mem(O_66 | O_0F | 0x6e, 0, dr, &ea, 0); /* movd */
            else
                op_mem(O_F3 | O_0F | 0x7e, 0, dr, &ea, 0); /* movq */
            if (sgn) {
                if (byte)
                    op_rr(O_66 | O_0F | 0x60, 0, dr, dr);       /* punpcklbw: each byte doubled */
                op_rr(O_66 | O_0F | 0x61, 0, dr, dr);           /* punpcklwd */
                vop_ri(O_66 | O_0F | 0x72, 4, dr, byte ? 24 : 16); /* psrad */
            } else {
                op_rr(O_66 | O_0F | 0xef, 0, FSCR0, FSCR0);
                if (byte)
                    op_rr(O_66 | O_0F | 0x60, 0, dr, FSCR0);
                op_rr(O_66 | O_0F | 0x61, 0, dr, FSCR0);
            }
        }
        return;
    }
    case X_VSUM: {
        u32 v = vloc(i->s0), T = FSCR0, U = FSCR1;
        int k = i->cc, fl = (int)i->imm;
        u32 add = k == M_F32 ? O_0F | 0x58 : k == M_F64 ? O_66 | O_0F | 0x58 : k == M_64 ? O_66 | O_0F | 0xd4 : O_66 | O_0F | 0xfe;
        if (fl >= 7) {
            add = O_66 | O_0F | (fl == 7 ? 0xeb : fl == 8 ? 0xdb : 0xef); /* por pand pxor: the lanes' bits combined */
        } else if (fl >= 1 && fl <= 4 && (k == M_F32 || k == M_F64)) {
            add = (k == M_F64 ? O_66 : 0) | O_0F | (fl == 1 ? 0x5f : 0x5d); /* maxps minps (pd) */
        } else if (fl >= 1 && fl <= 4) {
            static const u32 across[5] = { 0, O_38 | 0x3d, O_38 | 0x39, O_38 | 0x3f, O_38 | 0x3b }; /* pmaxsd pminsd pmaxud pminud */
            add = O_66 | O_0F | across[fl];
        }
        if (fl == 5 || fl == 6) {
            if (mem_bytes[k] == 1 && fl == 5) {
                op_rr(O_66 | O_0F | 0xef, 0, T, T);      /* pxor */
                op_rr(O_66 | O_0F | 0xf6, 0, T, v);      /* psadbw: two sums of eight */
            } else {
                if (mem_bytes[k] == 1) {
                    /* signed bytes: widened to words (each byte doubled, then shifted down with its sign) */
                    mov_rr(T, v);
                    op_rr(O_66 | O_0F | 0x60, 0, T, T);  /* punpcklbw */
                    vop_ri(O_66 | O_0F | 0x71, 4, T, 8); /* psraw 8 */
                    mov_rr(U, v);
                    op_rr(O_66 | O_0F | 0x68, 0, U, U);  /* punpckhbw */
                    vop_ri(O_66 | O_0F | 0x71, 4, U, 8);
                    op_rr(O_66 | O_0F | 0xfd, 0, T, U);  /* paddw */
                    op_rr(O_66 | O_0F | 0x75, 0, U, U);  /* pcmpeqw */
                } else {
                    op_rr(O_66 | O_0F | 0x75, 0, U, U);
                    mov_rr(T, v);
                    if (fl == 5) {
                        /* without sign: each word less 32768, which pmaddwd then reads right; added back at the end */
                        vop_ri(O_66 | O_0F | 0x71, 6, U, 15); /* psllw 15 */
                        op_rr(O_66 | O_0F | 0xef, 0, T, U);
                    }
                }
                vop_ri(O_66 | O_0F | 0x71, 2, U, 15); /* psrlw 15: ones */
                op_rr(O_66 | O_0F | 0xf5, 0, T, U);   /* pmaddwd: four sums of two */
                vop_ri(O_66 | O_0F | 0x70, U, T, 0x4e);
                op_rr(O_66 | O_0F | 0xfe, 0, U, T);
                vop_ri(O_66 | O_0F | 0x70, T, U, 0xb1);
                op_rr(O_66 | O_0F | 0xfe, 0, T, U);
                vsum_put(i, T, 1, 0);
                return;
            }
            vop_ri(O_66 | O_0F | 0x70, U, T, 0x4e); /* pshufd */
            op_rr(O_66 | O_0F | 0xfe, 0, U, T);     /* paddd */
            vsum_put(i, U, 1, 0);
            return;
        }
        /* halves, then (four lanes) quarters */
        vop_ri(O_66 | O_0F | 0x70, T, v, 0x4e);
        op_rr(add, 0, T, v);
        if (k == M_64 || k == M_F64) {
            vsum_put(i, T, k == M_64, 1);
            return;
        }
        vop_ri(O_66 | O_0F | 0x70, U, T, 0xb1);
        op_rr(add, 0, U, T);
        vsum_put(i, U, k != M_F32, 0);
        return;
    }
    case X_VGATH: {
        /* lane by lane, in order: pextrd the index, sign-extend it, load the element extended, pinsrd it */
        static const u32 ld[] = { O_0F | 0xbe, O_0F | 0xb6, O_0F | 0xbf, O_0F | 0xb7, 0x8b, 0x8b, 0x8b, 0x8b };
        u32 idx = vloc(i->s1), k;
        b = use(i->s0, SCR1);
        for (k = 0; k < 4; k++) {
            vop_ri(O_66 | O_0F | O_3A | 0x16, idx, SCR0, k); /* pextrd r32, xmm, k */
            op_rr(0x63, 1, SCR0, SCR0);                        /* movsxd */
            ea_base(&ea, b, 0);
            ea.idx = SCR0;
            ea.scale = i->sym;
            op_mem(ld[i->cc], 0, SCR0, &ea, 0);
            vop_ri(O_66 | O_0F | O_3A | 0x22, FSCR0, SCR0, k); /* pinsrd xmm, r32, k */
        }
        mov_rr(vloc(i->d), FSCR0);
        return;
    }
    case X_FUN: {
        /* how 0: op d, s (sqrtsd, roundsd: d's upper half is whatever it was); 1: fabs; 2: cvtsd2si into a general register */
        u32 sl = loc_of(i->s0);
        if (i->cc == 2) {
            dr = dst(i->d, SCR0);
            op_loc((u32)i->imm, i->w, dr, sl);
            fin(i->d, dr);
            return;
        }
        dr = dst(i->d, FSCR0);
        if (i->cc == 1) {
            if (sl != dr)
                mov_loc(dr, sl);
            ea_base(&ea, NOREG, 0);
            ea.sym = fconst_sym(i->sym ? (u64)0x7fffffffu << 32 | 0x7fffffffu : 0x7fffffffffffffffUL, 16);
            op_mem(O_0F | 0x54, 0, dr, &ea, 0); /* andps with the mask in the constant section */
        } else {
            if (sl != dr)
                op_rr(O_0F | 0x57, 0, dr, dr); /* xorps: sqrtss / roundss merge into dr's upper lanes */
            op_loc((u32)i->imm, 0, dr, sl);
            if ((i->imm & 0xff) == 0x0a || (i->imm & 0xff) == 0x0b)
                b1((u32)(i->imm >> 32) & 0xff);
        }
        fin(i->d, dr);
        return;
    }
    default:
        die("internal: x86-64 vector encoding");
    }
}

static int uses_ymm; /* the function has 256-bit values: vzeroupper before calls and returns */

static void vzeroupper(void)
{
    b1(0xc5);
    b1(0xf8);
    b1(0x77);
}

/* X_VEX: one instruction on registers, the form saying where each goes */
/* Do the two sources of packed instruction enc (form RVM) commute? Sums, products and the bitwise operations; not the
   scalar forms (the upper lanes are vvvv's) nor min / max (which operand comes out of an unordered pair). */
static int vex_commutes(u32 enc)
{
    u32 op = XE_OPC(enc), pp = XE_PP(enc);
    if (XE_MAP(enc) == 1 && pp <= 1 && (op == 0x58 || op == 0x59 || op == 0x54 || op == 0x56 || op == 0x57))
        return 1; /* vaddps / pd, vmulps / pd, vandps, vorps, vxorps */
    if (XE_MAP(enc) == 1 && pp == 1)
        return op == 0xfc || op == 0xfd || op == 0xfe || op == 0xd4 || op == 0xd5 || op == 0xdb || op == 0xeb || op == 0xef;
    return XE_MAP(enc) == 2 && pp == 1 && op == 0x40; /* vpmulld */
}

/* MCC_NOVFOLD: spilled sources are loaded into the scratch registers first, as before */
static int no_vfold(void)
{
    static int v = -1;
    if (v < 0)
        v = getenv("MCC_NOVFOLD") != 0;
    return v;
}

static void enc_vex(MIns *i)
{
    u32 enc = (u32)i->imm, dr = NOREG, ra, rv, rm, dl, al, bl, cl;
    int imm8 = (i->imm >> 32 & 1) ? (int)((u64)i->imm >> 40 & 0xff) : -1;
    switch (i->w) {
    case XF_RVM:
        rm = loc_of(i->s1);
        if (!is_spill(rm) && is_spill(loc_of(i->s0)) && !spill_cached(loc_of(i->s0), FSCR0) && imm8 < 0 && vex_commutes(enc) &&
            !no_vfold()) {
            /* the left source is the one in memory and the two commute: it is the r/m */
            EA ea;
            ea_spill(&ea, loc_of(i->s0));
            dr = xdst(i->d);
            vex_mem(enc, dr, rm, &ea, 0);
            break;
        }
        rv = xuse(i->s0, 0);
        if (is_spill(rm) && !spill_cached(rm, FSCR1) && rm_mem_ok(enc)) {
            /* the r/m source straight from its spill slot */
            EA ea;
            ea_spill(&ea, rm);
            dr = xdst(i->d);
            vex_mem(enc, dr, rv, &ea, imm8 >= 0 ? 1 : 0);
            break;
        }
        rm = xuse(i->s1, 1);
        dr = xdst(i->d);
        vex_rr(enc, dr, rv, rm);
        break;
    case XF_RM:
        rm = loc_of(i->s0);
        if (is_spill(rm) && !spill_cached(rm, FSCR1) && rm_mem_ok(enc)) {
            EA ea;
            ea_spill(&ea, rm);
            dr = xdst(i->d);
            vex_mem(enc, dr, NOREG, &ea, imm8 >= 0 ? 1 : 0);
            break;
        }
        rm = xuse(i->s0, 1);
        dr = xdst(i->d);
        vex_rr(enc, dr, NOREG, rm);
        break;
    case XF_MR:
        ra = xuse(i->s0, 1);
        dr = xdst(i->d);
        vex_rr(enc, ra, NOREG, dr);
        break;
    case XF_VMI:
        rm = xuse(i->s0, 1);
        dr = xdst(i->d);
        vex_rr(enc, XE_DIGIT(enc), dr, rm);
        break;
    case XF_RVMR:
        rv = xuse(i->s0, 0);
        rm = xuse(i->s1, 1);
        ra = xuse(i->s2, 2);
        dr = xdst(i->d);
        if (XHI(ra))
            die("internal: x86-64: xmm16-xmm31 as a blend's mask in %s", f->name);
        vex_rr(enc, dr, rv, rm);
        imm8 = (int)((ra & 15) << 4);
        break;
    case XF_DVM:
    case XF_DVMK:
        /* d = s0, then d = s1 * d + s2 (the 213 forms); d must not be where s1 or s2 still is */
        dl = loc_of(i->d);
        al = loc_of(i->s0);
        bl = loc_of(i->s1);
        cl = loc_of(i->s2);
        dr = is_spill(dl) || ((dl == bl || dl == cl) && dl != al) ? FSCR0 : dl;
        rv = xuse(i->s1, 1);
        rm = xuse(i->s2, 2);
        if (al != dr)
            mov_locw(dr, al, vw_of(i->s0));
        vex_rr(enc, dr, rv, rm);
        if (imm8 >= 0) { /* (vpternlog) before the copy below */
            b1((u32)imm8);
            imm8 = -1;
        }
        if (dr == FSCR0 && !is_spill(dl)) {
            vmov_rr(dl, dr, vw_of(i->d));
            dr = NOREG;
        }
        break;
    case XF_TEST:
        ra = xuse(i->s0, 0);
        rm = xuse(i->s1, 1);
        vex_rr(enc, ra, NOREG, rm);
        break;
    case XF_FMA:
        dl = loc_of(i->d);
        al = loc_of(i->s0);
        bl = loc_of(i->s1);
        cl = loc_of(i->s2);
        /* (a source in its spill slot is the instruction's r/m where the form has it there: no load before it) */
#define FMA_RM(e, d_, v_, src, k) \
    do { \
        u32 l_ = loc_of(src); \
        if (is_spill(l_) && !spill_cached(l_, (k) == 1 ? FSCR1 : FSCR2) && !no_vfold()) { \
            EA ea_; \
            ea_spill(&ea_, l_); \
            vex_mem(e, d_, v_, &ea_, 0); \
        } else { \
            vex_rr(e, d_, v_, xuse(src, k)); \
        } \
    } while (0)
        if (!is_spill(dl) && dl == cl && dl != al && dl != bl) {
            /* 231: d = vvvv * rm + d; the factors commute, so the one in memory (if one is) is the r/m */
            if (is_spill(al) && !is_spill(bl)) {
                FMA_RM(enc + 0x10, dl, bl, i->s0, 2);
            } else {
                rv = xuse(i->s0, 1);
                FMA_RM(enc + 0x10, dl, rv, i->s1, 2);
            }
            dr = NOREG;
            break;
        }
        if (!is_spill(dl) && (dl == al || dl == bl)) {
            rv = xuse(dl == al ? i->s1 : i->s0, 1);
            FMA_RM(enc, dl, rv, i->s2, 2); /* 213: d = vvvv * d + rm */
            dr = NOREG;
            break;
        }
        dr = is_spill(dl) || dl == cl ? FSCR0 : dl;
        mov_locw(dr, al, vw_of(i->s0));
        rv = xuse(i->s1, 1);
        FMA_RM(enc, dr, rv, i->s2, 2);
#undef FMA_RM
        if (dr == FSCR0 && !is_spill(dl)) {
            vmov_rr(dl, dr, vw_of(i->d));
            dr = NOREG;
        }
        break;
    case XF_FMAI:
        dl = loc_of(i->d);
        al = loc_of(i->s0);
        bl = loc_of(i->s1);
        cl = loc_of(i->s2);
        if (!is_spill(dl) && dl == cl && dl != al && dl != bl) {
            rv = xuse(i->s0, 1); /* 231: d = vvvv (a) * rm (b) + d (c) */
            if (is_spill(bl) && !spill_cached(bl, FSCR2) && !no_vfold()) {
                EA ea_;
                ea_spill(&ea_, bl);
                vex_mem(enc + 0x10, dl, rv, &ea_, 0);
            } else
                vex_rr(enc + 0x10, dl, rv, xuse(i->s1, 2));
            dr = NOREG;
            break;
        }
        /* 213: d = vvvv (a) * d (b) + rm (c); b into d first, or into the scratch where d holds a or c */
        dr = is_spill(dl) || ((dl == al || dl == cl) && dl != bl) ? FSCR0 : dl;
        if (bl != dr)
            mov_locw(dr, bl, vw_of(i->s1));
        rv = xuse(i->s0, 1);
        if (is_spill(cl) && !spill_cached(cl, FSCR2) && !no_vfold()) {
            EA ea_;
            ea_spill(&ea_, cl);
            vex_mem(enc, dr, rv, &ea_, 0);
        } else
            vex_rr(enc, dr, rv, xuse(i->s2, 2));
        if (dr == FSCR0 && !is_spill(dl)) {
            vmov_rr(dl, dr, vw_of(i->d));
            dr = NOREG;
        }
        break;
    default:
        die("internal: x86-64 vector form %d", i->w);
    }
    if (imm8 >= 0)
        b1((u32)imm8);
    if (dr != NOREG && i->d != NOREG)
        fin(i->d, dr);
}

static void encode(MIns *i)
{
    u32 dr, a, b, x, n;
    EA ea;
    int w = i->w;

    if (i->op >= X_VBIN && i->op <= X_FUN) {
        encode_vec(i);
        return;
    }
    switch (i->op) {
    case X_DEFREG:
        return;
    case X_VEX:
        enc_vex(i);
        return;
    case X_VEXM: {
        u32 enc = (u32)((u64)i->imm >> 32);
        b = i->s1 == NOREG ? NOREG : use(i->s1, SCR1);
        x = i->s2 == NOREG ? NOREG : use(i->s2, SCR0);
        mem_ea(i, b, x, (i32)(u32)i->imm, &ea);
        dr = NOREG;
        if (i->w & 1) {
            a = xuse(i->s0, 0);
            vex_mem(enc, a, NOREG, &ea, i->w & 2 ? 1 : 0);
        } else {
            a = i->w & 4 ? xuse(i->s0, 0) : NOREG;
            dr = xdst(i->d);
            vex_mem(enc, dr, a, &ea, i->w & 2 ? 1 : 0);
        }
        if (i->w & 2)
            b1(i->cc);
        if (!(i->w & 1))
            fin(i->d, dr);
        return;
    }
    case X_YZERO:
    case X_YONES:
        dr = xdst(i->d);
        if (i->op == X_YZERO)
            vex_rr(0x5ef, dr, dr, dr); /* vpxor xmm: the whole register */
        else
            if (i->w == 2) {
                vex_rr(VE(0x25, 3, 1, 0) | VE_Z, dr, dr, dr); /* vpternlogd 0xff */
                b1(0xff);
            } else if (XHI(dr)) {
                vex_rr(VE(0x25, 3, 1, 0) | (i->w ? VE_L : 0), dr, dr, dr); /* (no EVEX vpcmpeqd into a vector) */
                b1(0xff);
            } else {
                vex_rr(0x576 | (i->w ? 0x2000u : 0), dr, dr, dr); /* vpcmpeqd */
            }
        fin(i->d, dr);
        return;
    case X_YSIGN:
        dr = xdst(i->d);
        mov_ri(SCR0, i->cc == M_F64 ? (u64)1 << 63 : 0x80000000UL, i->cc == M_F64);
        vex_rr(0x56e | (i->cc == M_F64 ? 0x1000u : 0), FSCR1, NOREG, SCR0);                           /* vmovd / vmovq */
        vex_rr((i->cc == M_F64 ? (i->w == 2 ? 0x1659 : 0x659) : 0x658) | (i->w == 2 ? VE_Z : i->w ? 0x2000u : 0), dr, NOREG,
               FSCR1); /* vpbroadcastd / q */
        fin(i->d, dr);
        return;
    case X_YSPLAT: {
        int lane = i->cc, bits = lane == M_8S || lane == M_8U ? 8 : lane == M_16S || lane == M_16U ? 16
                              : lane == M_32 || lane == M_F32 ? 32 : 64;
        u32 L = i->w == 2 ? VE_Z : i->w ? 0x2000u : 0, s = xuse(i->s0, 1);
        dr = xdst(i->d);
        if (!is_xreg(i->s0)) {
            vex_rr(0x56e | (bits == 64 ? 0x1000u : 0), FSCR1, NOREG, s); /* vmovd / vmovq */
            s = FSCR1;
        }
        if (lane == M_F32)
            vex_rr(0x618 | L, dr, NOREG, s); /* vbroadcastss */
        else
            vex_rr((bits == 8 ? 0x678 : bits == 16 ? 0x679 : bits == 32 ? 0x658 : i->w == 2 ? 0x1659 : 0x659) | L, dr, NOREG,
                   s); /* vpbroadcastb w d q */
        fin(i->d, dr);
        return;
    }
    case X_YMOVLO:
        a = xuse(i->s0, 1);
        dr = xdst(i->d);
        vex_rr(0x128, dr, NOREG, a); /* vmovaps xmm: the upper part cleared */
        fin(i->d, dr);
        return;
    case X_GATHER: {
        u32 enc = (u32)i->imm, base, idx, g = loc_of(i->d);
        /* straight into the result's register unless that is the index's (the three must differ) */
        if (is_spill(g) || g == loc_of(i->s2) || getenv("MCC_NOGATHERD"))
            g = FSCR0;
        if (!i->w)
            vex_rr(0x576 | (enc & 0x2000u), FSCR1, FSCR1, FSCR1); /* every lane */
        if (i->s0 != NOREG) {
            if (loc_of(i->s0) != g)
                mov_locw(g, loc_of(i->s0), vw_of(i->s0));
        } else {
            vex_rr(0x5ef, g, g, g);
        }
        idx = xuse(i->s2, 2);
        base = use(i->s1, SCR0);
        ea_base(&ea, base, 0);
        ea.idx = idx;
        ea.scale = i->cc == 1 ? 0 : i->cc == 2 ? 1 : i->cc == 4 ? 2 : 3;
        vex_mem(enc, g, FSCR1, &ea, 0);
        if (is_spill(loc_of(i->d)))
            fin(i->d, FSCR0);
        else if (g != loc_of(i->d))
            vmov_rr(loc_of(i->d), g, vw_of(i->d));
        return;
    }
    case X_KMOVK:
        a = use(i->s0, SCR0);
        vex_rr(VE(0x92, 1, 0, 0), 1, NOREG, a); /* kmovw k1, r32 */
        return;
    case X_KTEST:
        a = xuse(i->s0, 0);
        b = xuse(i->s1, 1);
        vex_rr((u32)i->imm, 1, a, b); /* vptestm k1, a, b */
        dr = dst(i->d, SCR0);
        /* kmovq / kmovd / kmovw r, k1 */
        vex_rr(i->cc == 8 ? VE(0x93, 1, 3, 1) : i->cc == 4 ? VE(0x93, 1, 3, 0) : VE(0x93, 1, 0, 0), dr, NOREG, 1);
        fin(i->d, dr);
        return;
    case X_CPUID:
        b1(0x53); /* push rbx: cpuid writes it */
        mov_ri(RAX, (u64)(u32)i->imm, 0);
        mov_ri(RCX, (u64)i->imm >> 32, 0);
        b1(0x0f);
        b1(0xa2);
        if (i->cc)
            op_rr(0x89, 0, i->cc == 1 ? RBX : i->cc == 2 ? RCX : RDX, RAX);
        b1(0x5b);
        return;
    case X_RAW:
        if ((u64)i->imm > 0xffff)
            b1((u32)((u64)i->imm >> 16));
        if ((u64)i->imm > 0xff)
            b1((u32)((u64)i->imm >> 8));
        b1((u32)i->imm);
        return;
    case X_PREFETCH:
        a = i->s0 == NOREG ? NOREG : use(i->s0, SCR0);
        x = i->s1 == NOREG ? NOREG : use(i->s1, SCR1);
        mem_ea(i, a, x, i->imm, &ea);
        op_mem(O_0F | 0x18, 0, i->cc, &ea, 0);
        return;
    case X_MOV: {
        u32 dl = loc_of(i->d), sl = loc_of(i->s0);
        int vw = vw_of(i->d) > vw_of(i->s0) ? vw_of(i->d) : vw_of(i->s0);
        if (dl == NOREG || dl == sl)
            return;
        if (vw) {
            if (is_spill(dl) && is_spill(sl)) {
                ea_spill(&ea, sl);
                load_regw(FSCR0, &ea, vw);
                ea_spill(&ea, dl);
                store_regw(FSCR0, &ea, vw);
            } else if (is_spill(dl)) {
                ea_spill(&ea, dl);
                store_regw(sl, &ea, vw);
            } else {
                mov_locw(dl, sl, vw);
            }
            return;
        }
        if (is_spill(dl) && is_spill(sl)) {
            ea_spill(&ea, sl);
            load_reg(SCR0, &ea);
            ea_spill(&ea, dl);
            store_reg(SCR0, &ea);
        } else if (is_spill(dl)) {
            ea_spill(&ea, dl);
            store_reg(sl, &ea);
        } else {
            mov_loc(dl, sl);
        }
        return;
    }
    case X_MOVI:
        dr = dst(i->d, SCR0);
        if (zf_off < 0)
            zf_off = getenv("MCC_NOZFREUSE") != 0;
        if (i->imm == 0 && zf_end == (u32)text->len && dr != zf_reg && !zf_off && !is_spill(loc_of(i->d)) &&
            i[1].op == X_TEST && i[1].s0 == i[1].s1) {
            /* a zero between an or and the test of its result: made without touching the flags, so that the
               test can go */
            op_prefix(0xb8 | (dr & 7), 0, NOREG, NOREG, dr);
            b4(0);
            zf_end = (u32)text->len;
            return;
        }
        mov_ri(dr, (u64)i->imm, w);
        fin(i->d, dr);
        return;
    case X_FMOVI:
        dr = dst(i->d, FSCR0);
        if (i->imm == 0) {
            op_rr(O_0F | 0x57, 0, dr, dr); /* xorps */
        } else {
            ea_base(&ea, NOREG, 0);
            ea.sym = fconst_sym((u64)i->imm & (w ? ~(u64)0 : 0xffffffffu), w ? 8 : 4);
            op_mem((w ? O_F2 : O_F3) | O_0F | 0x10, 0, dr, &ea, 0); /* movss / movsd from the constant */
        }
        fin(i->d, dr);
        return;
    case X_LEA:
        dr = dst(i->d, SCR0);
        if (i->cc) {
            /* mov sym@GOTPCREL(%rip), dr: the address is in the symbol's slot */
            ea_base(&ea, NOREG, 0);
            ea.sym = i->sym;
            ea.rel = R_X64_GOTPCREL;
            op_mem(0x8b, 1, dr, &ea, 0);
            if (i->imm) {
                ea_base(&ea, dr, i->imm);
                op_mem(0x8d, 1, dr, &ea, 0);
            }
            fin(i->d, dr);
            return;
        }
        ea_base(&ea, NOREG, i->imm);
        ea.sym = i->sym;
        op_mem(0x8d, 1, dr, &ea, 0);
        fin(i->d, dr);
        return;
    case X_SLOTADDR:
        dr = dst(i->d, SCR0);
        if (i->sym == ARGSLOT)
            ea_frame(&ea, 16 + i->imm);
        else
            ea_local(&ea, f->slots[i->sym].off + i->imm);
        op_mem(0x8d, 1, dr, &ea, 0);
        fin(i->d, dr);
        return;
    case X_ADD: {
        u32 al = loc_of(i->s0), bl = loc_of(i->s1);
        dr = dst(i->d, SCR0);
        if (!is_spill(al) && !is_spill(bl) && al != dr && bl != dr) {
            ea_base(&ea, al, 0);
            ea.idx = bl;
            if ((bl & 7) == 4) { /* rsp cannot be an index */
                ea.base = bl;
                ea.idx = al;
            }
            op_mem(0x8d, w, dr, &ea, 0);
            fin(i->d, dr);
            return;
        }
        bin_int(i, 0x03, 0);
        return;
    }
    case X_SUB: bin_int(i, 0x2b, 1); return;
    case X_AND: bin_int(i, 0x23, 0); return;
    case X_OR: bin_int(i, 0x0b, 0); return;
    case X_XOR: bin_int(i, 0x33, 0); return;
    case X_IMUL: bin_int(i, O_0F | 0xaf, 0); return;
    case X_LEAX:
        a = use(i->s0, SCR0);
        x = use(i->s1, SCR1);
        dr = dst(i->d, SCR0);
        ea_base(&ea, a, 0);
        ea.idx = x;
        ea.scale = (int)i->imm;
        if ((x & 7) == 4 && x < 16 && i->imm == 0) { /* (rsp is no index; never scaled here) */
            ea.base = x;
            ea.idx = a;
        }
        op_mem(0x8d, w, dr, &ea, 0);
        fin(i->d, dr);
        return;
    case X_ADDI: {
        u32 al = loc_of(i->s0);
        dr = dst(i->d, SCR0);
        if (!is_spill(al) && al != dr) {
            ea_base(&ea, al, i->imm);
            op_mem(0x8d, w, dr, &ea, 0);
        } else {
            if (al != dr)
                mov_loc(dr, al);
            if (i->imm)
                alu_ri(0, w, dr, i->imm);
        }
        fin(i->d, dr);
        return;
    }
    case X_ANDI:
    case X_ORI:
    case X_XORI:
        dr = dst(i->d, SCR0);
        mov_loc(dr, loc_of(i->s0));
        alu_ri(i->op == X_ANDI ? 4 : i->op == X_ORI ? 1 : 6, w, dr, i->imm);
        fin(i->d, dr);
        return;
    case X_IMULI:
        dr = dst(i->d, SCR0);
        if (i->imm >= -128 && i->imm <= 127) {
            op_loc(0x6b, w, dr, loc_of(i->s0));
            b1((u32)i->imm);
        } else {
            op_loc(0x69, w, dr, loc_of(i->s0));
            b4((u32)i->imm);
        }
        fin(i->d, dr);
        return;
    case X_SHL:
    case X_SHR:
    case X_SAR:
    case X_SHLI:
    case X_SHRI:
    case X_SARI:
    case X_RORI: {
        static const u8 digit[] = { 4, 5, 7, 4, 5, 7, 1 };
        int byimm = i->op >= X_SHLI;
        dr = dst(i->d, SCR0);
        if (dr == RCX && !byimm)
            dr = SCR0; /* the count is there */
        mov_loc(dr, loc_of(i->s0));
        if (!byimm) {
            op_rr(0xd3, w, digit[i->op - X_SHL], dr);
        } else if (i->imm) {
            op_rr(0xc1, w, digit[i->op - X_SHL], dr);
            b1((u32)i->imm);
        }
        if (loc_of(i->d) == RCX && !byimm)
            mov_rr(RCX, dr);
        else
            fin(i->d, dr);
        return;
    }
    case X_NEG:
    case X_NOT:
        dr = dst(i->d, SCR0);
        mov_loc(dr, loc_of(i->s0));
        op_rr(0xf7, w, i->op == X_NEG ? 3 : 2, dr);
        fin(i->d, dr);
        return;
    case X_BSWAP:
        dr = dst(i->d, SCR0);
        mov_loc(dr, loc_of(i->s0));
        op_prefix(O_0F | 0xc8 | (dr & 7), w, NOREG, NOREG, dr);
        fin(i->d, dr);
        return;
    case X_BSF:
        dr = dst(i->d, SCR0);
        op_loc(O_0F | 0xbc, w, dr, loc_of(i->s0));
        fin(i->d, dr);
        return;
    case X_POPCNT:
        dr = dst(i->d, SCR0);
        op_loc(O_F3 | O_0F | 0xb8, w, dr, loc_of(i->s0));
        fin(i->d, dr);
        return;
    case X_CLZ:
        dr = dst(i->d, SCR0);
        op_loc(O_0F | 0xbd, w, dr, loc_of(i->s0)); /* bsr: the index of the highest bit */
        alu_ri(6, 0, dr, w ? 63 : 31);
        fin(i->d, dr);
        return;
    case X_CQO:
        if (w)
            b1(0x48);
        b1(0x99);
        return;
    case X_IDIV: op_loc(0xf7, w, 7, loc_of(i->s0)); return;
    case X_DIV: op_loc(0xf7, w, 6, loc_of(i->s0)); return;
    case X_MULH: op_loc(0xf7, 1, 4, loc_of(i->s0)); return;
    case X_IMULH: op_loc(0xf7, 1, 5, loc_of(i->s0)); return;
    case X_MOVSX8:
    case X_MOVZX8:
        dr = dst(i->d, SCR0);
        op_loc(O_0F | O_B8M | (i->op == X_MOVSX8 ? 0xbe : 0xb6), i->op == X_MOVSX8 && w, dr, loc_of(i->s0));
        fin(i->d, dr);
        return;
    case X_MOVSX16:
    case X_MOVZX16:
        dr = dst(i->d, SCR0);
        op_loc(O_0F | (i->op == X_MOVSX16 ? 0xbf : 0xb7), i->op == X_MOVSX16 && w, dr, loc_of(i->s0));
        fin(i->d, dr);
        return;
    case X_MOVSXD:
        dr = dst(i->d, SCR0);
        op_loc(0x63, 1, dr, loc_of(i->s0));
        fin(i->d, dr);
        return;
    case X_MOVZXD:
        dr = dst(i->d, SCR0);
        op_loc(0x8b, 0, dr, loc_of(i->s0));
        fin(i->d, dr);
        return;
    case X_CMP:
        a = use(i->s0, SCR0);
        op_loc(0x3b, w, a, loc_of(i->s1));
        return;
    case X_CMPI: {
        u32 al = loc_of(i->s0);
        int small = i->imm >= -128 && i->imm <= 127;
        if (is_spill(al)) {
            ea_spill(&ea, al);
            op_mem(small ? 0x83 : 0x81, w, 7, &ea, small ? 1 : 4);
        } else {
            op_rr(small ? 0x83 : 0x81, w, 7, al);
        }
        if (small)
            b1((u32)i->imm);
        else
            b4((u32)i->imm);
        return;
    }
    case X_TESTI: {
        u32 al = loc_of(i->s0);
        int wide = w && i->imm < 0; /* else the upper half adds nothing */
        if (is_spill(al)) {
            ea_spill(&ea, al);
            op_mem(0xf7, wide, 0, &ea, 4);
        } else {
            op_rr(0xf7, wide, 0, al);
        }
        b4((u32)i->imm);
        return;
    }
    case X_TEST:
        a = use(i->s0, SCR0);
        b = i->s1 == i->s0 ? a : use(i->s1, SCR1);
        if (zf_off < 0)
            zf_off = getenv("MCC_NOZFREUSE") != 0;
        if (i->s1 == i->s0 && zf_end == (u32)text->len && zf_reg == a && zf_w == w && !zf_off)
            return;
        op_rr(0x85, w, b, a);
        return;
    case X_FCMP:
        a = use(i->s0, FSCR0);
        op_loc((w ? O_66 : 0) | O_0F | 0x2e, 0, a, loc_of(i->s1)); /* ucomiss / ucomisd */
        return;
    case X_SETCC:
        dr = dst(i->d, SCR0);
        if (i->cc >= CC_FEQ) {
            op_rr(O_0F | O_B8M | 0x90 | (i->cc == CC_FEQ ? CC_NP : CC_P), 0, 0, SCR1);
            op_rr(O_0F | O_B8M | 0x90 | (i->cc == CC_FEQ ? CC_E : CC_NE), 0, 0, dr);
            op_rr(O_B8R | O_B8M | (i->cc == CC_FEQ ? 0x20 : 0x08), 0, SCR1, dr); /* and / or */
        } else {
            op_rr(O_0F | O_B8M | 0x90 | i->cc, 0, 0, dr);
        }
        op_rr(O_0F | O_B8M | 0xb6, 0, dr, dr);
        fin(i->d, dr);
        return;
    case X_CMOV: {
        /* d = cc ? s0 : s1 */
        u32 tl = loc_of(i->s0), el = loc_of(i->s1);
        int cc = i->cc;
        dr = dst(i->d, SCR0);
        if (cc == CC_FEQ) { /* as "not equal" with the sides exchanged */
            u32 t = tl;
            tl = el;
            el = t;
            cc = CC_FNE;
        }
        if (cc == CC_FNE) {
            if (tl == dr) {
                if (el != dr) {
                    jf_cc(CC_FNE);
                    mov_loc(dr, el);
                    jf_here();
                }
            } else {
                if (el != dr)
                    mov_loc(dr, el);
                op_loc(O_0F | 0x40 | CC_NE, w, dr, tl);
                op_loc(O_0F | 0x40 | CC_P, w, dr, tl);
            }
        } else if (tl == dr) {
            if (el != dr)
                op_loc(O_0F | 0x40 | (u32)(cc ^ 1), w, dr, el);
        } else {
            if (el != dr)
                mov_loc(dr, el);
            op_loc(O_0F | 0x40 | (u32)cc, w, dr, tl);
        }
        fin(i->d, dr);
        return;
    }
    case X_FSEL: {
        u32 tl = loc_of(i->s0), el = loc_of(i->s1);
        int vw = vw_of(i->d);
        dr = dst(i->d, FSCR0);
        if (tl == dr) {
            if (el != dr) {
                jf_cc(i->cc);
                mov_locw(dr, el, vw);
                jf_here();
            }
        } else {
            if (el != dr)
                mov_locw(dr, el, vw);
            jf_cc(i->cc ^ 1);
            mov_locw(dr, tl, vw);
            jf_here();
        }
        fin(i->d, dr);
        return;
    }
    case X_LOAD: {
        static const u32 ops[] = { O_0F | 0xbe, O_0F | 0xb6, O_0F | 0xbf, O_0F | 0xb7, 0x8b, 0x8b, 0x8b, 0x8b, 0, 0, 0, 0x63 }; /* M_V*: none */
        int fp = i->d >= VREG0 ? mf.vclass[i->d - VREG0] & 1 : i->d >= XMM0;
        a = i->s0 == NOREG ? NOREG : use(i->s0, SCR0);
        x = i->s1 == NOREG ? NOREG : use(i->s1, SCR1);
        mem_ea(i, a, x, i->imm, &ea);
        dr = dst(i->d, fp ? FSCR0 : SCR0);
        if (i->cc == M_V128 || i->cc == M_V256 || i->cc == M_V512) {
            load_regw(dr, &ea, mem_bytes[i->cc]);
            fin(i->d, dr);
            return;
        }
        if (fp)
            op_mem((mem_bytes[i->cc] == 8 ? O_F2 : O_F3) | O_0F | 0x10, 0, dr, &ea, 0);
        else
            op_mem(ops[i->cc], i->cc == M_64 || i->cc == M_F64 || i->cc == LOAD_SIGNED32, dr, &ea, 0);
        fin(i->d, dr);
        return;
    }
    case X_STORE: {
        u32 vl = loc_of(i->s0);
        int fp = i->s0 >= VREG0 ? mf.vclass[i->s0 - VREG0] & 1 : i->s0 >= XMM0;
        b = i->s1 == NOREG ? NOREG : use(i->s1, SCR1);
        x = i->s2 == NOREG ? NOREG : use(i->s2, SCR0);
        mem_ea(i, b, x, i->imm, &ea);
        if (x == SCR0 && is_spill(vl) && !fp)
            ea_join(&ea); /* three spilled operands, two registers: the address is put together first (from the ea, whose base
                             is rbp for a frame slot: b was NOREG there, and the lea of b + x lost the frame) */
        a = use(i->s0, fp ? FSCR0 : SCR0);
        n = mem_bytes[i->cc];
        if (i->cc == M_V128 || i->cc == M_V256 || i->cc == M_V512)
            store_regw(a, &ea, (int)n);
        else if (fp)
            op_mem((n == 8 ? O_F2 : O_F3) | O_0F | 0x11, 0, a, &ea, 0);
        else if (n == 1)
            op_mem(O_B8R | 0x88, 0, a, &ea, 0);
        else
            op_mem((n == 2 ? O_66 : 0) | 0x89, n == 8, a, &ea, 0);
        return;
    }
    case X_STOREI: {
        i64 val = i->imm >> 32;
        b = i->s1 == NOREG ? NOREG : use(i->s1, SCR1);
        x = i->s2 == NOREG ? NOREG : use(i->s2, SCR0);
        mem_ea(i, b, x, (i32)(u32)i->imm, &ea);
        n = mem_bytes[i->cc];
        if (n == 1) {
            op_mem(0xc6, 0, 0, &ea, 1);
            b1((u32)val);
        } else if (n == 2) {
            op_mem(O_66 | 0xc7, 0, 0, &ea, 2);
            b1((u32)val);
            b1((u32)val >> 8);
        } else {
            op_mem(0xc7, n == 8, 0, &ea, 4);
            b4((u32)val);
        }
        return;
    }
    case X_ADDM: bin_mem(i, 0x03, 0); return;
    case X_SUBM: bin_mem(i, 0x2b, 0); return;
    case X_ANDM: bin_mem(i, 0x23, 0); return;
    case X_ORM: bin_mem(i, 0x0b, 0); return;
    case X_XORM: bin_mem(i, 0x33, 0); return;
    case X_IMULM: bin_mem(i, O_0F | 0xaf, 0); return;
    case X_FADDM: bin_mem(i, 0x58, 1); return;
    case X_FMULM: bin_mem(i, 0x59, 1); return;
    case X_FSUBM: bin_mem(i, 0x5c, 1); return;
    case X_FDIVM: bin_mem(i, 0x5e, 1); return;
    case X_CMPM:
        b = i->s1 == NOREG ? NOREG : use(i->s1, SCR1);
        x = i->s2 == NOREG ? NOREG : use(i->s2, SCR0);
        mem_ea(i, b, x, i->imm, &ea);
        if (x == SCR0 && is_spill(loc_of(i->s0)))
            ea_join(&ea);
        a = use(i->s0, SCR0);
        op_mem(i->cc ? 0x39 : 0x3b, w, a, &ea, 0);
        return;
    case X_RMW:
        b = i->s1 == NOREG ? NOREG : use(i->s1, SCR1);
        x = i->s2 == NOREG ? NOREG : use(i->s2, SCR0);
        mem_ea(i, b, x, i->imm, &ea);
        if (x == SCR0 && is_spill(loc_of(i->s0)))
            ea_join(&ea);
        a = use(i->s0, SCR0);
        if (mem_bytes[i->cc] == 1)
            op_mem(O_B8R | (i->w << 3), 0, a, &ea, 0);
        else
            op_mem(i->w << 3 | 1, i->cc == M_64, a, &ea, 0);
        return;
    case X_RMWI: {
        i64 val = i->imm >> 32;
        b = i->s1 == NOREG ? NOREG : use(i->s1, SCR1);
        x = i->s2 == NOREG ? NOREG : use(i->s2, SCR0);
        mem_ea(i, b, x, (i32)(u32)i->imm, &ea);
        if (mem_bytes[i->cc] == 1) {
            op_mem(0x80, 0, i->w, &ea, 1);
            b1((u32)val);
        } else if (val >= -128 && val <= 127) {
            op_mem(0x83, i->cc == M_64, i->w, &ea, 1);
            b1((u32)val);
        } else {
            op_mem(0x81, i->cc == M_64, i->w, &ea, 4);
            b4((u32)val);
        }
        return;
    }
    case X_CMPMI: {
        i64 val = i->imm >> 32;
        b = i->s1 == NOREG ? NOREG : use(i->s1, SCR1);
        x = i->s2 == NOREG ? NOREG : use(i->s2, SCR0);
        mem_ea(i, b, x, (i32)(u32)i->imm, &ea);
        if (mem_bytes[i->cc] == 1) {
            op_mem(0x80, 0, 7, &ea, 1);
            b1((u32)val);
        } else if (val >= -128 && val <= 127) {
            op_mem(0x83, w, 7, &ea, 1);
            b1((u32)val);
        } else {
            op_mem(0x81, w, 7, &ea, 4);
            b4((u32)val);
        }
        return;
    }
    case X_FMAX: bin_fp(i, 0x5f, 0); return;
    case X_FMIN: bin_fp(i, 0x5d, 0); return;
    case X_FADD: bin_fp(i, 0x58, 1); return;
    case X_FMUL: bin_fp(i, 0x59, 1); return;
    case X_FSUB: bin_fp(i, 0x5c, 0); return;
    case X_FDIV: bin_fp(i, 0x5e, 0); return;
    case X_FNEG: {
        u32 sl = loc_of(i->s0);
        dr = dst(i->d, FSCR0);
        if (sl != dr)
            mov_loc(dr, sl);
        ea_base(&ea, NOREG, 0);
        ea.sym = fconst_sym(w ? (u64)1 << 63 : (u64)0x80000000u << 32 | 0x80000000u, 16);
        op_mem(O_0F | 0x57, 0, dr, &ea, 0); /* xorps with the sign bits */
        fin(i->d, dr);
        return;
    }
    case X_SITOF:
        dr = dst(i->d, FSCR0);
        op_rr(O_0F | 0x57, 0, dr, dr); /* xorps: cvtsi2ss writes the low lane only and would wait for dr's last writer */
        op_loc((w ? O_F2 : O_F3) | O_0F | 0x2a, i->cc, dr, loc_of(i->s0));
        fin(i->d, dr);
        return;
    case X_UITOF:
        dr = dst(i->d, FSCR0);
        op_rr(O_0F | 0x57, 0, dr, dr); /* xorps (as X_SITOF) */
        if (!i->cc) {
            op_loc(0x8b, 0, SCR0, loc_of(i->s0)); /* the upper half cleared */
            op_rr((w ? O_F2 : O_F3) | O_0F | 0x2a, 1, dr, SCR0);
        } else {
            /* a value with the top bit set is halved, keeping the lowest bit for the rounding, and doubled after */
            mov_loc(SCR0, loc_of(i->s0));
            op_rr(0x85, 1, SCR0, SCR0);
            jf(0x70 | CC_S);
            op_rr((w ? O_F2 : O_F3) | O_0F | 0x2a, 1, dr, SCR0);
            b1(0xeb); /* jmp over the rest */
            n = (u32)text->len;
            b1(0);
            jf_here();
            mov_rr(SCR1, SCR0);
            op_rr(0xd1, 1, 5, SCR1); /* shr 1 */
            alu_ri(4, 0, SCR0, 1);
            op_rr(0x0b, 1, SCR1, SCR0);
            op_rr((w ? O_F2 : O_F3) | O_0F | 0x2a, 1, dr, SCR1);
            op_rr((w ? O_F2 : O_F3) | O_0F | 0x58, 0, dr, dr);
            text->p[n] = (u8)(text->len - n - 1);
        }
        fin(i->d, dr);
        return;
    case X_BITCAST:
        if (i->cc) {
            dr = dst(i->d, FSCR0);
            op_loc(O_66 | O_0F | 0x6e, w, dr, loc_of(i->s0)); /* movd / movq xmm, r/m */
        } else {
            u32 sl = loc_of(i->s0);
            dr = dst(i->d, SCR0);
            if (is_spill(sl))
                op_loc(0x8b, w, dr, sl); /* the bits straight from the spill slot */
            else
                op_rr(O_66 | O_0F | 0x7e, w, sl, dr); /* movd / movq r, xmm */
        }
        fin(i->d, dr);
        return;
    case X_FTOSI:
        dr = dst(i->d, SCR0);
        op_loc((i->cc ? O_F2 : O_F3) | O_0F | 0x2c, w, dr, loc_of(i->s0));
        fin(i->d, dr);
        return;
    case X_FTOUI: {
        u32 pre = (i->cc ? O_F2 : O_F3) | O_0F;
        dr = dst(i->d, SCR0);
        if (!w) {
            op_loc(pre | 0x2c, 1, dr, loc_of(i->s0));
            op_rr(0x8b, 0, dr, dr);
        } else {
            /* from 2^63 up: convert what is above 2^63 and put the top bit back */
            a = use(i->s0, FSCR0);
            mov_ri(SCR0, i->cc ? 0x43e0000000000000UL : 0x5f000000UL, i->cc);
            op_rr(O_66 | O_0F | 0x6e, i->cc, FSCR1, SCR0);
            op_rr((i->cc ? O_66 : 0) | O_0F | 0x2e, 0, a, FSCR1);
            jf(0x70 | CC_AE);
            op_rr(pre | 0x2c, 1, dr, a);
            b1(0xeb);
            n = (u32)text->len;
            b1(0);
            jf_here();
            mov_rr(FSCR0, a);
            op_rr(pre | 0x5c, 0, FSCR0, FSCR1);
            op_rr(pre | 0x2c, 1, dr, FSCR0);
            op_rr(O_0F | 0xba, 1, 7, dr); /* btc 63 */
            b1(63);
            text->p[n] = (u8)(text->len - n - 1);
        }
        fin(i->d, dr);
        return;
    }
    case X_FCVT:
        dr = dst(i->d, FSCR0);
        if (loc_of(i->s0) != dr)
            op_rr(O_0F | 0x57, 0, dr, dr); /* xorps: cvtss2sd / cvtsd2ss merge into dr's upper lanes */
        op_loc((w ? O_F3 : O_F2) | O_0F | 0x5a, 0, dr, loc_of(i->s0));
        fin(i->d, dr);
        return;
    case X_JMP:
        b1(0xe9);
        add_fixup((u32)i->imm, FK_JMP);
        return;
    case X_JCC:
        if (i->cc == CC_FNE) {
            b1(0x0f);
            b1(0x80 | CC_NE);
            add_fixup((u32)i->imm, FK_JCC_PAIR);
            b1(0x0f);
            b1(0x80 | CC_P);
            add_fixup((u32)i->imm, FK_JCC_PAIR);
        } else if (i->cc == CC_FEQ) {
            b1(0x70 | CC_P);
            b1(6);
            b1(0x0f);
            b1(0x80 | CC_E);
            add_fixup((u32)i->imm, FK_JCC_JP);
        } else {
            b1(0x0f);
            b1(0x80 | i->cc);
            add_fixup((u32)i->imm, FK_JCC);
        }
        return;
    case X_CALL:
        if (uses_ymm && !i->cc)
            vzeroupper();
        b1(0xe8);
        obj_add_reloc(obj, arm64_text_sec, (u32)text->len, R_X64_PLT32, i->sym, -4);
        b4(0);
        return;
    case X_CALLR:
        if (uses_ymm && !i->cc)
            vzeroupper(); /* (the callee's address is in a general register or the frame) */
        op_loc(0xff, 0, 2, loc_of(i->s0));
        return;
    case X_RET:
        if (uses_ymm && !i->cc)
            vzeroupper();
        epilogue();
        return;
    case X_ALLOCA:
        if (i->imm == 1) {
            dr = dst(i->d, SCR0);
            mov_rr(dr, RSP);
            fin(i->d, dr);
        } else if (i->imm == 2) {
            mov_loc(RSP, loc_of(i->s0));
        } else {
            dr = dst(i->d, SCR0);
            mov_loc(SCR0, loc_of(i->s0));
            alu_ri(0, 1, SCR0, 15);
            alu_ri(4, 1, SCR0, -16);
            op_rr(0x2b, 1, RSP, SCR0);
            ea_base(&ea, RSP, (i64)align_up(outargs, 16));
            op_mem(0x8d, 1, dr, &ea, 0);
            fin(i->d, dr);
        }
        return;
    case X_FRAMEADDR:
        dr = dst(i->d, SCR0);
        if (i->imm == 0) {
            mov_rr(dr, RBP);
        } else if (i->imm == 1) {
            ea_base(&ea, RBP, 8);
            load_reg(dr, &ea);
        } else if (i->imm == 3) {
            mov_rr(dr, RSP);
        } else {
            op_prefix(0x8d, 1, dr, NOREG, NOREG); /* lea dr, [rip - 7]: this instruction */
            b1((dr & 7) << 3 | 5);
            b4(0xfffffff9U);
        }
        fin(i->d, dr);
        return;
    case X_TLS:
        if (i->cc == 2) {
            /* lea sym@tlsgd(%rip), %rdi; call __tls_get_addr@PLT, with the prefixes the ABI gives the pair */
            if (uses_ymm)
                vzeroupper();
            b1(0x66);
            b1(0x48);
            b1(0x8d);
            b1(0x3d);
            obj_add_reloc(obj, arm64_text_sec, (u32)text->len, R_X64_TLSGD, i->sym, -4);
            b4(0);
            b1(0x66);
            b1(0x66);
            b1(0x48);
            b1(0xe8);
            obj_add_reloc(obj, arm64_text_sec, (u32)text->len, R_X64_PLT32, sym_tlsga, -4);
            b4(0);
            if (i->imm) {
                ea_base(&ea, RAX, i->imm);
                op_mem(0x8d, 1, RAX, &ea, 0);
            }
            return;
        }
        if (i->cc == 1) {
            /* mov %fs:0, dr; add sym@gottpoff(%rip), dr: the offset from the thread pointer is in a slot */
            dr = dst(i->d, SCR0);
            ea_base(&ea, NOREG, opt_windows ? WIN_TP : 0);
            ea.fs = 1;
            op_mem(0x8b, 1, dr, &ea, 0);
            ea_base(&ea, NOREG, 0);
            ea.sym = i->sym;
            ea.rel = R_X64_GOTTPOFF;
            op_mem(0x03, 1, dr, &ea, 0);
            if (i->imm) {
                ea_base(&ea, dr, i->imm);
                op_mem(0x8d, 1, dr, &ea, 0);
            }
            fin(i->d, dr);
            return;
        }
        /* the thread pointer is at fs:0; the thread's copy of the object lies a fixed way below it */
        dr = dst(i->d, SCR0);
        ea_base(&ea, NOREG, opt_windows ? WIN_TP : 0);
        ea.fs = 1;
        op_mem(0x8b, 1, dr, &ea, 0);
        ea_base(&ea, dr, 0);
        ea.force32 = 1;
        op_mem(0x8d, 1, dr, &ea, 0);
        obj_add_reloc(obj, arm64_text_sec, (u32)text->len - 4, R_X64_TPOFF32, i->sym, i->imm);
        fin(i->d, dr);
        return;
    case X_ATOMIC: {
        u32 code = (u32)i->imm, kind = code & 255, lg = code >> 8 & 3;
        u32 pre = lg == 1 ? O_66 : 0, bop = lg == 0 ? O_B8R : 0;
        int w8 = lg == 3;
        ea_base(&ea, RDI, 0);
        switch (kind) {
        case ATOM_XCHG:
            op_mem(pre | bop | (lg == 0 ? 0x86 : 0x87), w8, RSI, &ea, 0);
            mov_rr(RAX, RSI);
            break;
        case ATOM_SUB:
            op_rr(0xf7, 1, 3, RSI);
            /* fall through */
        case ATOM_ADD:
            b1(0xf0);
            op_mem(pre | bop | O_0F | (lg == 0 ? 0xc0 : 0xc1), w8, RSI, &ea, 0); /* lock xadd */
            mov_rr(RAX, RSI);
            break;
        case ATOM_CAS:
            b1(0xf0);
            op_mem(pre | bop | O_0F | (lg == 0 ? 0xb0 : 0xb1), w8, RDX, &ea, 0); /* lock cmpxchg */
            break;
        default: {
            u32 top;
            op_mem(lg == 0 ? O_0F | 0xb6 : lg == 1 ? O_0F | 0xb7 : 0x8b, w8, RAX, &ea, 0);
            top = (u32)text->len;
            mov_rr(SCR0, RAX);
            op_rr(kind == ATOM_OR ? 0x0b : kind == ATOM_XOR ? 0x33 : 0x23, 1, SCR0, RSI);
            if (kind == ATOM_NAND)
                op_rr(0xf7, 1, 2, SCR0);
            b1(0xf0);
            op_mem(pre | bop | O_0F | (lg == 0 ? 0xb0 : 0xb1), w8, SCR0, &ea, 0);
            b1(0x70 | CC_NE);
            b1(top - (u32)text->len - 1);
        }
        }
        /* the old value, zero-extended from its size */
        if (lg == 0)
            op_rr(O_0F | O_B8M | 0xb6, 0, RAX, RAX);
        else if (lg == 1)
            op_rr(O_0F | 0xb7, 0, RAX, RAX);
        else if (lg == 2)
            op_rr(0x8b, 0, RAX, RAX);
        return;
    }
    case X_MFENCE:
        b1(0x0f);
        b1(0xae);
        b1(0xf0);
        return;
    case X_UD2:
        b1(0x0f);
        b1(0x0b);
        return;
    case X_VASAVE: {
        i64 base = f->slots[i->sym].off;
        for (n = 0; n < 6; n++) {
            ea_local(&ea, base + 8 * (i64)n);
            store_reg(arg_gr[n], &ea);
        }
        if (opt_no_fp)
            return; /* (-mgeneral-regs-only: nobody passes any, and they are not ours to read) */
        op_rr(O_B8R | O_B8M | 0x84, 0, RAX, RAX); /* test al, al: were any xmm registers used? */
        jf(0x70 | CC_E);
        for (n = 0; n < 8; n++) {
            ea_local(&ea, base + 48 + 16 * (i64)n);
            op_mem(O_0F | 0x29, 0, XMM0 + n, &ea, 0); /* movaps */
        }
        jf_here();
        return;
    }
    case X_ASM:
        asm_emit(i);
        return;
    }
    die("internal: x86-64 encoding: op %d", i->op);
}

/* The register of each operand of an inline assembly statement. Nothing
   is shared, so an output may be written before the inputs are read. */
static void asm_assign(const AsmStmt *st, u8 *regs)
{
    static const u8 pool[] = { RDI, RSI, R8, R9, RCX, RDX, RAX, RBX, R12, R13, R14, R15 };
    u64 taken = st->clobbers;
    u32 k, pi = 0;
    for (k = 0; k < st->nops; k++)
        if (st->ops[k].reg >= 0)
            taken |= (u64)1 << st->ops[k].reg;
    for (k = 0; k < st->nops; k++) {
        const AsmOp *o = &st->ops[k];
        regs[k] = 0xff;
        if (o->kind == 'i' || o->tied >= 0)
            continue;
        if (o->reg >= 0) {
            regs[k] = (u8)o->reg;
            continue;
        }
        while (pi < sizeof pool && (taken >> pool[pi] & 1))
            pi++;
        if (pi == sizeof pool)
            die("%s: inline assembly has too many operands", f->name);
        regs[k] = pool[pi++];
    }
    for (k = 0; k < st->nops; k++)
        if (st->ops[k].kind != 'i' && st->ops[k].tied >= 0)
            regs[k] = st->ops[k].reg >= 0 ? (u8)st->ops[k].reg : regs[st->ops[k].tied];
}

static void sel_asm(u32 v)
{
    Ins *i = &f->ins[v];
    const AsmStmt *st = &asm_stmts[f->ins[i->c].a];
    u8 regs[64];
    u32 k, arg = 0, o;
    u64 pmask = 0, defs = st->clobbers;
    MIns *m;

    if (st->dev) {
        /* device code in a function made for both sides: the host's copy cannot do it */
        emit(X_UD2, 0, NOREG, NOREG, NOREG);
        for (o = 1; o < f->nins; o++)
            if (f->ins[o].op == OP_ASMOUT && f->ins[o].blk && f->ins[o].a == v && uses[o]) {
                int fl = f->ins[o].ty == IT_F32 || f->ins[o].ty == IT_F64;
                m = emit(fl ? X_FMOVI : X_MOVI, f->ins[o].ty == IT_I64 || f->ins[o].ty == IT_F64, VREG0 + o, NOREG, NOREG);
                m->imm = 0;
            }
        return;
    }
    asm_assign(st, regs);
    for (k = 0; k < st->nops; k++) {
        const AsmOp *op = &st->ops[k];
        if (op->kind == 'm' || (op->kind == 'r' && op->out != 1)) {
            move_to(regs[k], f->xargs[i->a + arg++]);
            pmask |= (u64)1 << regs[k];
        }
        if (op->kind == 'r' && op->out)
            defs |= (u64)1 << regs[k];
    }
    m = emit(X_ASM, 0, NOREG, NOREG, NOREG);
    m->imm = f->ins[i->c].a;
    m->pmask = pmask;
    has_calls = 1; /* it may push or call: a frame, and the stack aligned */
    asm_saved |= defs;
    for (k = 0; k < 48; k++)
        if ((defs >> k & 1) && ((target.allocatable[0] | target.allocatable[1]) >> k & 1))
            emit(X_DEFREG, 1, k, NOREG, NOREG);
    if (!alink) {
        alink = (u32 *)xmalloc(f->nins * sizeof(u32));
        memset(alink, 0, f->nins * sizeof(u32));
        for (o = 1; o < f->nins; o++)
            if (f->ins[o].op == OP_ASMOUT && f->ins[o].blk) {
                alink[o] = alink[f->ins[o].a];
                alink[f->ins[o].a] = o;
            }
    }
    for (o = alink[v]; o; o = alink[o])
        if (uses[o])
            emit(X_MOV, 1, VREG0 + o, regs[f->ins[o].b], NOREG);
}

/* the name of general register r as an operand of `size` bytes (0: the high byte of a, b, c, d) */
static void asm_regname(char *to, u32 r, u32 size)
{
    static const char *const low[8] = { "ax", "cx", "dx", "bx", "sp", "bp", "si", "di" };
    if (r >= 8)
        sprintf(to, "%%r%u%s", r, size == 8 ? "" : size == 4 ? "d" : size == 2 ? "w" : "b");
    else if (size == 0 && r < 4)
        sprintf(to, "%%%ch", low[r][0]);
    else if (size <= 1 && r < 4)
        sprintf(to, "%%%cl", low[r][0]);
    else if (size <= 1)
        sprintf(to, "%%%sl", low[r]);
    else
        sprintf(to, "%%%s%s", size == 8 ? "r" : size == 4 ? "e" : "", low[r]);
}

/* Puts the operands into the text of an inline assembly statement and assembles it here. */
static void asm_emit(MIns *i)
{
    const AsmStmt *st = &asm_stmts[i->imm];
    u8 regs[64];
    Buf b;
    const char *t, *file;
    char tmp[24];
    u32 line, col, k;

    asm_assign(st, regs);
    memset(&b, 0, sizeof b);
    loc_decode(st->loc, &file, &line, &col);
    for (t = st->tmpl; *t; t++) {
        int mod = 0;
        const AsmOp *op;
        if (*t != '%' || *++t == '%') {
            buf_u8(&b, (u8)*t);
            continue;
        }
        if (((*t | 32) >= 'a' && (*t | 32) <= 'z') && (t[1] == '[' || (t[1] >= '0' && t[1] <= '9')))
            mod = *t++;
        if (*t == '[') {
            const char *e = strchr(t, ']');
            u32 name = e ? intern(t + 1, (size_t)(e - t - 1)) : 0;
            for (k = 0; k < st->nops; k++)
                if (st->ops[k].name == name && name)
                    break;
            t = e ? e : t;
        } else if (*t >= '0' && *t <= '9') {
            k = (u32)(*t - '0');
            if (t[1] >= '0' && t[1] <= '9')
                k = k * 10 + (u32)(*++t - '0');
        } else {
            k = st->nops;
        }
        if (k >= st->nops)
            die("%s:%u: error: bad operand reference in inline assembly", file, line);
        op = &st->ops[k];
        if (op->kind == 'i') {
            /* %c0 and %P0: the bare number or name */
            if (mod != 'c' && mod != 'P' && mod != 'p')
                buf_u8(&b, '$');
            buf_put(&b, op->text, strlen(op->text));
        } else if (op->kind == 'm' || mod == 'a') {
            asm_regname(tmp + 1, regs[k], 8);
            tmp[0] = '(';
            strcat(tmp, ")");
            buf_put(&b, tmp, strlen(tmp));
        } else {
            u32 size = mod == 'b' ? 1 : mod == 'h' ? 0 : mod == 'w' ? 2 : mod == 'k' ? 4 : mod == 'q' ? 8 : op->cls;
            asm_regname(tmp, regs[k], size);
            buf_put(&b, tmp, strlen(tmp));
        }
    }
    for (k = 0; k < st->nops; k++)
        if (st->ops[k].out && st->ops[k].text) { /* "=@cc": setcc, and the whole register */
            char set[64];
            asm_regname(tmp, regs[k], 1);
            sprintf(set, "\n\tset%.8s %s\n\tmovzbl %s, ", st->ops[k].text, tmp, tmp);
            asm_regname(tmp, regs[k], 4);
            buf_put(&b, set, strlen(set));
            buf_put(&b, tmp, strlen(tmp));
        }
    if (opt_asm_text) {
        /* -S: the text is what was asked for */
        buf_put(opt_asm_text, b.p, b.len);
        buf_u8(opt_asm_text, '\n');
    } else {
        gas_text((char *)b.p, b.len, arm64_text_sec, file, line, 0);
    }
    buf_free(&b);
    text = &obj->sec[arm64_text_sec]; /* new sections may have moved the table */
}

static u32 fx_start(const Fixup *fx)
{
    return fx->off - (fx->kind == FK_JMP ? 1 : 2);
}

static u32 fx_long(const Fixup *fx)
{
    return fx->kind == FK_JMP ? 5 : 6;
}

static u32 fx_len(const Fixup *fx)
{
    return fx->state == 2 ? 0 : fx->state == 1 ? 2 : fx_long(fx);
}

/* ---- jump tables ----
   A switch comes here as a tree of blocks that each compare one value with a constant and branch (the IR has two
   ways out of a block). After allocation, a block that ends "cmp L, c; jcc" whose ways lead through blocks that are
   nothing but such a comparison of the same location is the root of one: when the constants are dense enough, the
   root ends instead with an indexed jump through a table of the places the tree would have led to, one for each
   value from the least constant to the greatest, and the tree's inner blocks, reached by nothing else, are not
   written. The table follows the function's code: 32-bit distances from itself, so nothing is relocated.
   (An interpreter's switch: eight compares and branches a turn, and its time went with the branch predictor's luck
   in where the function was placed.) MCC_NOJTAB: off. */
#define JT_NONE 0xffffffffU
typedef struct JTab {
    u32 root, loc, n, ncut, lea_off;
    u32 *tgt;
    u32 below, above; /* where the values under and over the table go (below JT_NONE: where those over go) */
    i64 lo;
    int w, uns;
} JTab;
static JTab *jtabs;
static u32 njtab, capjtab;
static u32 *jt_of; /* per block: its table's index + 1 */
static u8 *jt_dead;

/* Block k ends (strict: is nothing but) a comparison of a location with a constant and a branch on it: the location,
   the constant, the condition, and where it goes when the condition holds and when not; the number of instructions. */
static u32 jt_node(u32 k, int strict, u32 *loc, int *w, i64 *c, int *cc, u32 *taken, u32 *fall)
{
    const MBlock *mb = &mf.blk[k];
    const MIns *e = mf.ins + mb->first + mb->n, *j, *cm;
    u32 n = 2;
    if (mb->n < 2)
        return 0;
    j = e - 1;
    if (j->op == X_JMP) {
        if (mb->n < 3)
            return 0;
        *fall = (u32)j->imm;
        j--;
        n = 3;
    } else {
        if (k + 1 >= mf.nblk)
            return 0;
        *fall = k + 1;
    }
    cm = j - 1;
    if (j->op != X_JCC || (strict && mb->n != n))
        return 0;
    if (cm->op == X_CMPI && cm->s0 != NOREG) {
        *c = cm->imm;
    } else if (cm->op == X_TEST && cm->s0 == cm->s1 && cm->s0 != NOREG) {
        *c = 0;
    } else {
        return 0;
    }
    *cc = j->cc;
    if (cm->op == X_TEST) {
        if (*cc == CC_S)
            *cc = CC_L;
        else if (*cc == CC_NS)
            *cc = CC_GE;
        else if (*cc != CC_E && *cc != CC_NE && *cc != CC_L && *cc != CC_GE && *cc != CC_LE && *cc != CC_G)
            return 0; /* (after a test the unsigned conditions say other things: no carry) */
    }
    switch (*cc) {
    case CC_E: case CC_NE: case CC_L: case CC_GE: case CC_LE: case CC_G: case CC_B: case CC_AE: case CC_BE: case CC_A:
        break;
    default:
        return 0;
    }
    *loc = loc_of(cm->s0);
    if (*loc == NOREG || (!is_spill(*loc) && *loc >= XMM0))
        return 0;
    *w = cm->w;
    *taken = (u32)j->imm;
    return n;
}

static int jt_holds(int cc, i64 v, i64 c)
{
    switch (cc) {
    case CC_E: return v == c;
    case CC_NE: return v != c;
    case CC_L: case CC_B: return v < c;
    case CC_GE: case CC_AE: return v >= c;
    case CC_LE: case CC_BE: return v <= c;
    }
    return v > c;
}

/* where the tree under root sends the value v */
static u32 jt_dest(u32 root, u32 loc, int w, i64 v)
{
    u32 k = root, l, t, fl, hops;
    int w2, cc;
    i64 c;
    for (hops = 0; hops < 64; hops++) {
        if (k >= mf.nblk)
            return JT_NONE;
        if (k == root && hops)
            return k; /* (round a loop to the switch again) */
        if (k != root) {
            /* a block of nothing (copies between a place and itself, a jump): where it goes */
            const MBlock *mb = &mf.blk[k];
            u32 i, e = mb->first + mb->n;
            for (i = mb->first; i < e; i++) {
                const MIns *m = &mf.ins[i];
                if (!(m->op == X_MOV && m->d != NOREG && m->s0 != NOREG && loc_of(m->d) == loc_of(m->s0)) &&
                    !(m->op == X_JMP && i + 1 == e))
                    break;
            }
            if (i == e) {
                k = mb->n && mf.ins[e - 1].op == X_JMP ? (u32)mf.ins[e - 1].imm : k + 1;
                continue;
            }
        }
        if (!jt_node(k, k != root, &l, &w2, &c, &cc, &t, &fl) || l != loc || w2 != w)
            return k;
        k = jt_holds(cc, v, c) ? t : fl;
    }
    return JT_NONE;
}

static void jt_plan(void)
{
    static int off = -1;
    /* comparisons in the tree, at least (MCC_JTMIN=N). Cases at random on a Xeon (their bodies made selects, so two
       or three cases a comparison): the table is 12 % faster than a tree of 7 comparisons, 6 to 13 % slower than one
       of 5 or 3; cases in a fixed order (bench.c interp: 15 comparisons) and mcc itself run the same either way */
    static u32 jt_min = 7;
    u32 k, n, *stack, *seen, nstamp = 0;
    u8 *child;
    njtab = 0;
    free(jt_of);
    free(jt_dead);
    jt_of = 0;
    jt_dead = 0;
    if (off < 0) {
        off = getenv("MCC_NOJTAB") != 0;
        if (getenv("MCC_JTMIN"))
            jt_min = (u32)atoi(getenv("MCC_JTMIN"));
    }
    if (off || mf.nblk < 6 || opt_level < 2)
        return;
    for (n = 0; n < mf.n; n++)
        if (mf.ins[n].op == X_ASM)
            return; /* (the assembler keeps places in the text: nothing moves, see relax) */
    child = (u8 *)xmalloc(mf.nblk);
    memset(child, 0, mf.nblk);
    stack = (u32 *)xmalloc(mf.nblk * sizeof(u32));
    seen = (u32 *)xmalloc(mf.nblk * sizeof(u32));
    memset(seen, 0, mf.nblk * sizeof(u32));
    /* the blocks that another comparison of the same location leads to are not roots */
    for (k = 0; k < mf.nblk; k++) {
        u32 loc, t[2], l2, t2, f2, j;
        int w, w2, cc;
        i64 c;
        if (!jt_node(k, 0, &loc, &w, &c, &cc, &t[0], &t[1]))
            continue;
        for (j = 0; j < 2; j++)
            if (t[j] < mf.nblk && t[j] != k && jt_node(t[j], 1, &l2, &w2, &c, &cc, &t2, &f2) && l2 == loc && w2 == w)
                child[t[j]] = 1;
    }
    for (k = 0; k < mf.nblk; k++) {
        u32 loc, t, fl, sp = 0, nodes = 0, ncut, i, below, above, *tg;
        int w, cc, sgn = 0, uns = 0, ok = 1;
        i64 c, lo = 0, hi = 0, v;
        JTab *jt;
        if (child[k] || !(ncut = jt_node(k, 0, &loc, &w, &c, &cc, &t, &fl)))
            continue;
        /* the tree: its constants, and whether it compares as signed or as unsigned values */
        nstamp++;
        stack[sp++] = k;
        seen[k] = nstamp;
        while (sp && ok) {
            u32 b = stack[--sp], l2, j, tt[2];
            int w2;
            if (!jt_node(b, b != k, &l2, &w2, &c, &cc, &tt[0], &tt[1]) || l2 != loc || w2 != w)
                continue; /* a way out */
            sgn |= cc == CC_L || cc == CC_GE || cc == CC_LE || cc == CC_G;
            uns |= cc == CC_B || cc == CC_AE || cc == CC_BE || cc == CC_A;
            if (!nodes || c < lo)
                lo = c;
            if (!nodes || c > hi)
                hi = c;
            if (++nodes > 200)
                ok = 0;
            for (j = 0; j < 2; j++) {
                if (tt[j] >= mf.nblk)
                    ok = 0;
                else if (seen[tt[j]] != nstamp) {
                    seen[tt[j]] = nstamp;
                    stack[sp++] = tt[j];
                }
            }
        }
        /* unsigned: as numbers from 0 up, so the constants must be ones that are the same either way */
        if (!ok || nodes < jt_min || (sgn && uns) || (uns && lo < 0) || hi - lo >= 1024 || hi - lo + 1 > (i64)nodes * 6 ||
            lo < -0x7fffffffL || hi > 0x7ffffff0L || (!w && uns && hi >= 0x7fffffffL))
            continue;
        n = (u32)(hi - lo + 1);
        tg = (u32 *)xmalloc(n * sizeof(u32));
        for (i = 0, v = lo; i < n && ok; i++, v++)
            ok = (tg[i] = jt_dest(k, loc, w, v)) != JT_NONE;
        above = jt_dest(k, loc, w, hi + 1);
        below = uns && lo == 0 ? above : jt_dest(k, loc, w, lo - 1);
        if (getenv("MCC_JTLOG"))
            fprintf(stderr, "jtab: root %lu lo %ld n %lu nodes %lu below %lu (n %lu) above %lu (n %lu) ok %d\n", (unsigned long)k, (long)lo, (unsigned long)n,
                    (unsigned long)nodes, (unsigned long)below, below < mf.nblk ? (unsigned long)mf.blk[below].n : 0, (unsigned long)above,
                    above < mf.nblk ? (unsigned long)mf.blk[above].n : 0, ok);
        if (!ok || above == JT_NONE || below == JT_NONE) {
            free(tg);
            continue;
        }
        /* a place that reads the flags as it is come to wants the comparison before it */
        for (i = 0; i < n + 2 && ok; i++) {
            u32 d = i < n ? tg[i] : i == n ? above : below;
            const MBlock *db = &mf.blk[d];
            if (db->n && (mf.ins[db->first].op == X_JCC || mf.ins[db->first].op == X_SETCC || mf.ins[db->first].op == X_CMOV ||
                          mf.ins[db->first].op == X_FSEL))
                ok = 0;
        }
        if (!ok) {
            free(tg);
            continue;
        }
        if (njtab == capjtab) {
            capjtab = capjtab ? capjtab * 2 : 8;
            jtabs = (JTab *)xrealloc(jtabs, capjtab * sizeof(JTab));
        }
        jt = &jtabs[njtab++];
        jt->root = k;
        jt->loc = loc;
        jt->n = n;
        jt->ncut = ncut;
        jt->tgt = tg;
        jt->below = below == above ? JT_NONE : below;
        jt->above = above;
        jt->lo = lo;
        jt->w = w;
        jt->uns = uns;
        jt->lea_off = 0;
    }
    if (njtab) {
        /* what is still reached: the inner blocks of the trees that are not, are not written */
        u32 sp = 0;
        jt_of = (u32 *)xmalloc(mf.nblk * sizeof(u32));
        memset(jt_of, 0, mf.nblk * sizeof(u32));
        for (k = 0; k < njtab; k++)
            jt_of[jtabs[k].root] = k + 1;
        jt_dead = (u8 *)xmalloc(mf.nblk);
        memset(jt_dead, 1, mf.nblk);
#define JT_REACH(x) \
    if ((x) < mf.nblk && jt_dead[x]) { \
        jt_dead[x] = 0; \
        stack[sp++] = (x); \
    }
        JT_REACH(0)
        while (sp) {
            u32 b = stack[--sp], i, end = mf.blk[b].first + mf.blk[b].n;
            const JTab *jt = jt_of[b] ? &jtabs[jt_of[b] - 1] : 0;
            if (jt) {
                end -= jt->ncut;
                for (i = 0; i < jt->n; i++)
                    JT_REACH(jt->tgt[i])
                JT_REACH(jt->above)
                if (jt->below != JT_NONE)
                    JT_REACH(jt->below)
            } else {
                for (i = 0; i < mf.blk[b].nsucc; i++)
                    JT_REACH(mf.blk[b].succ[i])
                if (b + 1 < mf.nblk && (!mf.blk[b].n || (mf.ins[end - 1].op != X_JMP && mf.ins[end - 1].op != X_RET && mf.ins[end - 1].op != X_TAIL)))
                    JT_REACH(b + 1)
            }
            for (i = mf.blk[b].first; i < end; i++)
                if (mf.ins[i].op == X_JCC || mf.ins[i].op == X_JMP)
                    JT_REACH((u32)mf.ins[i].imm)
        }
#undef JT_REACH
        /* (only a block that is nothing but a comparison is left out: what else is not reached stays as it was) */
        for (k = 0; k < mf.nblk; k++)
            if (jt_dead[k]) {
                u32 loc, t, fl;
                int w, cc;
                i64 c;
                if (!jt_node(k, 1, &loc, &w, &c, &cc, &t, &fl))
                    jt_dead[k] = 0;
            }
    }
    free(child);
    free(stack);
    free(seen);
}

/* A block that ends "jcc T" and falls into a block that is nothing but "jmp L", L the top of the loop the two are in
   (at or above them; T further up, or below): the way back was two branches a trip. Made "jncc L" and "jmp T" (no
   jump where T follows). The block of the jump is one an edge was split into (copies that came to nothing); only
   where nothing else jumps to it. A dot product loop whose exit stood above it: 9 instructions an element, now 8.
   MCC_NOBRBACK: off. */
static void br_back(void)
{
    static int off = -1;
    u32 *refs, k, i;
    if (off < 0)
        off = getenv("MCC_NOBRBACK") != 0;
    if (off || mf.nblk < 2)
        return;
    refs = (u32 *)xmalloc(mf.nblk * sizeof(u32));
    memset(refs, 0, mf.nblk * sizeof(u32));
    for (k = 0; k < mf.nblk; k++) {
        for (i = 0; i < mf.blk[k].nsucc; i++)
            if (mf.blk[k].succ[i] < mf.nblk && mf.blk[k].succ[i] != k + 1)
                refs[mf.blk[k].succ[i]]++;
        for (i = mf.blk[k].first; i < mf.blk[k].first + mf.blk[k].n; i++)
            if ((mf.ins[i].op == X_JCC || mf.ins[i].op == X_JMP) && (u32)mf.ins[i].imm < mf.nblk)
                refs[(u32)mf.ins[i].imm]++;
    }
    for (k = 0; k + 1 < mf.nblk; k++) {
        MBlock *x = &mf.blk[k], *y = &mf.blk[k + 1];
        MIns *jc, *jm;
        u32 t, l, e = y->first + y->n;
        if (!x->n || !y->n || refs[k + 1])
            continue;
        jc = &mf.ins[x->first + x->n - 1];
        jm = &mf.ins[e - 1];
        if (jc->op != X_JCC || jm->op != X_JMP)
            continue;
        for (i = y->first; i + 1 < e; i++) {
            const MIns *m = &mf.ins[i];
            if (!(m->op == X_MOV && m->d != NOREG && m->s0 != NOREG && loc_of(m->d) == loc_of(m->s0)))
                break;
        }
        if (i + 1 < e)
            continue;
        t = (u32)jc->imm;
        l = (u32)jm->imm;
        if (l > k || t == k + 1 || l == k + 1 || t == l || !(t > k || t < l))
            continue;
        jc->cc ^= 1;
        jc->imm = l;
        jm->imm = t;
        for (i = 0; i < x->nsucc; i++)
            if (x->succ[i] == t)
                x->succ[i] = l;
        for (i = 0; i < y->nsucc; i++)
            if (y->succ[i] == l)
                y->succ[i] = t;
        if (t == k + 2)
            y->n--; /* (it falls into T) */
    }
    free(refs);
}

/* The end of a root: the value less the least constant as an index, the values outside sent where the tree sent
   them, and the jump. r10 and r11 are free here (no instruction is under way). */
static void jt_emit(JTab *jt)
{
    if (jt->below != JT_NONE) {
        EA ea;
        int small = jt->lo >= -128 && jt->lo <= 127;
        if (is_spill(jt->loc)) {
            ea_spill(&ea, jt->loc);
            op_mem(small ? 0x83 : 0x81, jt->w, 7, &ea, small ? 1 : 4);
        } else {
            op_rr(small ? 0x83 : 0x81, jt->w, 7, jt->loc);
        }
        if (small)
            b1((u32)jt->lo);
        else
            b4((u32)jt->lo);
        b1(0x0f);
        b1(0x80 | (jt->uns ? CC_B : CC_L));
        add_fixup(jt->below, FK_JCC);
    }
    op_loc(0x8b, jt->w, SCR0, jt->loc); /* (32 bits: the upper half cleared) */
    if (jt->lo) {
        op_rr(0x81, jt->w, 0, SCR0); /* add */
        b4((u32)(0 - jt->lo));
    }
    op_rr(0x81, jt->w, 7, SCR0); /* cmp */
    b4(jt->n - 1);
    b1(0x0f);
    b1(0x80 | CC_A);
    add_fixup(jt->above, FK_JCC);
    b1(0x4c); /* lea table(%rip), %r11 */
    b1(0x8d);
    b1(0x1d);
    jt->lea_off = (u32)text->len;
    b4(0);
    b1(0x4f); /* movslq (%r11,%r10,4), %r10 */
    b1(0x63);
    b1(0x14);
    b1(0x93);
    b1(0x4d); /* add %r11, %r10 */
    b1(0x01);
    b1(0xda);
    b1(0x41); /* jmp *%r10 */
    b1(0xff);
    b1(0xe2);
}

/* After relax: the tables, behind the code. */
static void jt_tables(const u32 *blk_off)
{
    u32 k, i;
    for (k = 0; k < njtab; k++) {
        JTab *jt = &jtabs[k];
        u32 tab;
        while (text->len & 3)
            b1(0xcc);
        tab = (u32)text->len;
        put_u32le(text->p + jt->lea_off, tab - (jt->lea_off + 4));
        for (i = 0; i < jt->n; i++)
            b4(blk_off[jt->tgt[i]] - tab);
        free(jt->tgt);
        jt->tgt = 0;
    }
    njtab = 0;
}

static int opt_nojj = -1; /* MCC_NOJJ: jumps to a jump stay */
static int opt_nojccj = -1;

/* Where control that comes to offset off ends up after the unconditional jumps (long forms, as written) there. */
static u32 jmp_lands(const u32 *blk_off, u32 off)
{
    u32 hops;
    for (hops = 0; hops < 8; hops++) {
        u32 lo = 0, hi = nfixups;
        while (lo < hi) {
            u32 mid = (lo + hi) / 2;
            if (fx_start(&fixups[mid]) < off)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (lo == nfixups || fx_start(&fixups[lo]) != off || fixups[lo].kind != FK_JMP)
            break;
        off = blk_off[fixups[lo].target];
    }
    return off;
}

/* The jumps between blocks were all written in their long forms. Here "jcc A; jmp B; A:" becomes
   "jncc B" (when the two are in one block), jumps to the next instruction go, and the rest become short where the distance allows; the
   code moves together and the relocations made since first_rel move with it. (Not with inline assembly
   in the function: the assembler keeps places in its text.) */
static void relax(u32 *blk_off, u32 first_rel, int fixed)
{
    u32 k, j, bi, removed = 0, src, dst, *cut, *nb;
    u8 *tgt;
    int changed;
    if (opt_nojj < 0)
        opt_nojj = getenv("MCC_NOJJ") != 0;

    if (fixed) {
        for (k = 0; k < nfixups; k++)
            put_u32le(text->p + fixups[k].off, blk_off[fixups[k].target] - (fixups[k].off + 4));
        return;
    }
    if (!opt_nojj) {
        /* a jump to a block that is only a jump goes to where that one goes (clang: branch folding); the block stays
           for whatever falls into it */
        u32 *jf = (u32 *)xmalloc((mf.nblk + 1) * sizeof(u32));
        for (bi = 0; bi < mf.nblk; bi++)
            jf[bi] = 0xffffffffU;
        for (k = 0, bi = 0; k < nfixups; k++) {
            while (bi < mf.nblk && blk_off[bi] < fixups[k].off - 1)
                bi++;
            for (; bi < mf.nblk && blk_off[bi] == fixups[k].off - 1; bi++)
                if (fixups[k].kind == FK_JMP && text->p[fixups[k].off - 1] == 0xe9)
                    jf[bi] = k;
        }
        for (k = 0; k < nfixups; k++) {
            u32 hops = 0, t = fixups[k].target;
            while (jf[t] != 0xffffffffU && jf[t] != k && hops++ < 8)
                t = fixups[jf[t]].target;
            fixups[k].target = t;
        }
        free(jf);
    }
    /* which blocks a jump still goes to, now that jumps to jumps go past them (MCC_NOJCCJ: any block start stops
       the swap below, as before) */
    if (opt_nojccj < 0)
        opt_nojccj = getenv("MCC_NOJCCJ") != 0;
    tgt = (u8 *)xmalloc(mf.nblk + 1);
    memset(tgt, opt_nojccj, mf.nblk + 1);
    for (k = 0; k < nfixups; k++)
        tgt[fixups[k].target] = 1;
    for (k = 0, bi = 0; k + 1 < nfixups; k++) {
        Fixup *a = &fixups[k], *b = &fixups[k + 1];
        int reached = 0;
        while (bi < mf.nblk && blk_off[bi] < b->off - 1)
            bi++;
        for (j = bi; j < mf.nblk && blk_off[j] == b->off - 1; j++)
            reached |= tgt[j];
        if (reached)
            continue; /* the second jump starts a block: others come to it */
        if (a->kind == FK_JCC && b->kind == FK_JMP && a->off + 5 == b->off &&
            (blk_off[a->target] == b->off + 4 ||
             (!opt_nojccj && jmp_lands(blk_off, blk_off[a->target]) == jmp_lands(blk_off, b->off + 4)))) {
            text->p[a->off - 1] ^= 1;
            a->target = b->target;
            b->state = 2;
        }
    }
    free(tgt);
    cut = (u32 *)xmalloc((nfixups + 1) * sizeof(u32)); /* bytes taken out before each jump */
    nb = (u32 *)xmalloc((mf.nblk + 1) * sizeof(u32));  /* where the blocks start now */
    do {
        changed = 0;
        removed = 0;
        bi = 0;
        for (k = 0; k <= nfixups; k++) {
            u32 st = k < nfixups ? fx_start(&fixups[k]) : 0xffffffffU;
            while (bi < mf.nblk && blk_off[bi] <= st) {
                nb[bi] = blk_off[bi] - removed;
                bi++;
            }
            cut[k] = removed;
            if (k < nfixups)
                removed += fx_long(&fixups[k]) - fx_len(&fixups[k]);
        }
        for (k = 0; k < nfixups; k++) {
            Fixup *fx = &fixups[k];
            u32 at = fx_start(fx) - cut[k];
            i64 d;
            if (fx->state == 2)
                continue;
            d = (i64)nb[fx->target] - (i64)(at + 2);
            if (nb[fx->target] > at)
                d -= fx_len(fx) - 2; /* what follows comes nearer when this gets short */
            if (fx->kind != FK_JCC_JP && nb[fx->target] == at + fx_len(fx)) {
                fx->state = 2;
                changed = 1;
            } else if (fx->state == 0 && d >= -128 && d <= 127) {
                fx->state = 1;
                changed = 1;
            }
        }
    } while (changed);
    src = dst = nfixups ? fx_start(&fixups[0]) : (u32)text->len;
    for (k = 0; k < nfixups; k++) {
        Fixup *fx = &fixups[k];
        u32 st = fx_start(fx), op = text->p[fx->off - 1];
        memmove(text->p + dst, text->p + src, st - src);
        dst += st - src;
        src = st + fx_long(fx);
        if (fx->state == 1) {
            text->p[dst] = (u8)(fx->kind == FK_JMP ? 0xeb : 0x70 | (op & 15));
            text->p[dst + 1] = (u8)(nb[fx->target] - (dst + 2));
            if (fx->kind == FK_JCC_JP)
                text->p[dst - 1] = 2;
            dst += 2;
        } else if (fx->state == 0) {
            if (fx->kind != FK_JMP)
                text->p[dst++] = 0x0f;
            text->p[dst++] = (u8)op;
            put_u32le(text->p + dst, nb[fx->target] - (dst + 4));
            dst += 4;
        }
    }
    memmove(text->p + dst, text->p + src, text->len - src);
    text->len -= src - dst;
    for (k = first_rel, bi = 0; k < obj->nrel[arm64_text_sec]; k++) {
        ObjReloc *r = &obj->rel[arm64_text_sec][k];
        while (bi < nfixups && fx_start(&fixups[bi]) < r->off)
            bi++;
        r->off -= cut[bi];
    }
    for (k = 0, bi = 0; k < nrow; k++) {
        while (bi < nfixups && fx_start(&fixups[bi]) < row_off[k])
            bi++;
        row_off[k] -= cut[bi];
    }
    for (k = 0, bi = 0; k < ncfi; k++) {
        while (bi < nfixups && fx_start(&fixups[bi]) < cfi[k].off)
            bi++;
        cfi[k].off -= cut[bi];
    }
    if (opt_debug)
        for (k = 0, bi = 0; k <= mf.n; k++) {
            while (bi < nfixups && fx_start(&fixups[bi]) < moff[k])
                bi++;
            moff[k] -= cut[bi];
        }
    for (k = 0, bi = 0; k < njtab; k++) {
        while (bi < nfixups && fx_start(&fixups[bi]) < jtabs[k].lea_off)
            bi++;
        jtabs[k].lea_off -= cut[bi];
    }
    memcpy(blk_off, nb, mf.nblk * sizeof(u32)); /* (jt_tables: where the blocks are now) */
    free(cut);
    free(nb);
}

/* -g: a DWARF expression for where machine location l (a register or a spill slot) is; byref: the variable
   is in memory at the address held there */
static u32 place_expr(u8 *e, u32 l, int byref)
{
    u32 n = 0, dw;
    i64 off;
    if (l >= SPILL0) {
        off = -(i64)(spill_base + 8 * (l - SPILL0 + 1)) - 16; /* rbp is the frame's address - 16 */
        e[n++] = 0x91;                                        /* DW_OP_fbreg */
        do {
            u32 byte = (u32)(off & 0x7f);
            off >>= 7;
            if ((off == 0 && !(byte & 0x40)) || (off == -1 && (byte & 0x40))) {
                e[n++] = (u8)byte;
                break;
            }
            e[n++] = (u8)(byte | 0x80);
        } while (1);
        if (byref)
            e[n++] = 0x06; /* DW_OP_deref */
        return n;
    }
    if (l < 16) {
        static const u8 dwreg[16] = {0, 2, 1, 3, 7, 6, 4, 5, 8, 9, 10, 11, 12, 13, 14, 15};
        dw = dwreg[l];
    } else if (l >= XMM0 && l < XMM16) {
        dw = 17 + l - XMM0;
    } else if (XHI(l)) {
        dw = 67 + l - XMM16;
    } else {
        return 0;
    }
    if (dw >= 32) {
        e[n++] = byref ? 0x92 : 0x90; /* DW_OP_bregx N 0, DW_OP_regx N */
        e[n++] = (u8)dw;
        if (byref)
            e[n++] = 0;
    } else if (byref) {
        e[n++] = (u8)(0x70 + dw); /* DW_OP_bregN 0 */
        e[n++] = 0;
    } else {
        e[n++] = (u8)(0x50 + dw); /* DW_OP_regN */
    }
    return n;
}

/* -g: where the function's variables are. Those still in a stack slot are there throughout; for the others,
   each value that was the variable's (opt_promote marked them) is where the allocator put it, wherever it is
   live. Positions of the allocator are turned into code offsets through the instructions' offsets. */
static void var_places(u32 start, u32 body_at)
{
    u32 k, v, b, i, j, sl, nslot = mf.n + mf.nblk + 1, *ss, *se, *byslot, cap = 64, *rs, *re, *one, *seen, nseen;
    if (!dwarf_vars(f->sym))
        return;
    byslot = (u32 *)xmalloc((f->nslots + 1) * sizeof(u32));
    memset(byslot, 0, (f->nslots + 1) * sizeof(u32));
    for (k = dwarf_vars(f->sym); k; k = dwarf_var_next(k)) {
        u32 sl = dwarf_var_slot(k);
        if (sl >= f->nslots)
            continue;
        byslot[sl] = k;
        if (f->slots[sl].size && has_frame && realign) {
            /* below the aligned top: DW_OP_breg7 (rsp) frame_size + off, from the end of the prologue */
            u8 e[12];
            u32 len = 0;
            i64 x = (i64)frame_size + f->slots[sl].off;
            e[len++] = 0x77;
            do {
                u32 byte = (u32)(x & 0x7f);
                x >>= 7;
                if ((x == 0 && !(byte & 0x40)) || (x == -1 && (byte & 0x40))) {
                    e[len++] = (u8)byte;
                    break;
                }
                e[len++] = (u8)(byte | 0x80);
            } while (1);
            dwarf_var_place(k, body_at - start, moff[mf.n] - start, e, len, 0);
        } else if (f->slots[sl].size && has_frame)
            dwarf_var_frame(k, f->slots[sl].off - 16);
    }
    ss = (u32 *)xmalloc(nslot * sizeof(u32));
    se = (u32 *)xmalloc(nslot * sizeof(u32));
    memset(ss, 0, nslot * sizeof(u32));
    memset(se, 0, nslot * sizeof(u32));
    for (b = 0; b < mf.nblk; b++) {
        MBlock *mb = &mf.blk[b];
        for (i = mb->first; i < mb->first + mb->n; i++) {
            ss[i + b] = moff[i] - start;
            se[i + b] = moff[i + 1] - start;
        }
        ss[mb->first + mb->n + b] = se[mb->first + mb->n + b] = moff[mb->first + mb->n] - start;
    }
    rs = (u32 *)xmalloc(cap * sizeof(u32));
    re = (u32 *)xmalloc(cap * sizeof(u32));
    one = (u32 *)xmalloc((f->nslots + 1) * sizeof(u32)); /* by slot: its one value, 0 none, ~0 more */
    memset(one, 0, (f->nslots + 1) * sizeof(u32));
    /* (value, slot) pairs already placed: many instructions resolve to one value (ir_resolve), and each would add the value's
       whole set of ranges again (predict.c under -g: 123 M places for 1598 variables, 25 s of sorting) */
    for (nseen = 64; nseen < 2 * (f->nins + f->ndv); nseen *= 2)
        ;
    seen = (u32 *)xmalloc(2 * nseen * sizeof(u32));
    memset(seen, 0, 2 * nseen * sizeof(u32));
    for (j = 1; j < f->nins + f->ndv; j++) {
        Ins *in;
        u32 d, l, n, len, sl, rank;
        u8 e[12];
        if (j < f->nins) {
            v = j;
            sl = f->ins[v].var;
        } else {
            v = f->dv[2 * (j - f->nins)];
            sl = f->dv[2 * (j - f->nins) + 1];
        }
        if (!sl || (sl -= 1) >= f->nslots || !byslot[sl])
            continue;
        v = ir_resolve(f, v);
        in = &f->ins[v];
        if (in->op == OP_NOP || (in->blk == 0 && in->op != OP_CONST && in->op != OP_FCONST))
            continue;
        one[sl] = !one[sl] || one[sl] == v ? v : ~0U;
        if (!in->blk)
            continue;
        {
            u32 hh = ((v * 2654435761U) ^ (sl * 40503U)) & (nseen - 1);
            while (seen[2 * hh] && (seen[2 * hh] != v || seen[2 * hh + 1] != sl))
                hh = (hh + 1) & (nseen - 1);
            if (seen[2 * hh])
                continue;
            seen[2 * hh] = v;
            seen[2 * hh + 1] = sl;
        }
        d = ra_dense(v);
        if (d == NOREG || (l = mf.loc[d]) == NOREG)
            continue;
        len = place_expr(e, l, dwarf_var_byref(byslot[sl]));
        if (!len)
            continue;
        n = ra_ranges(d, rs, re, cap);
        if (n > cap) {
            cap = n;
            rs = (u32 *)xrealloc(rs, cap * sizeof(u32));
            re = (u32 *)xrealloc(re, cap * sizeof(u32));
            ra_ranges(d, rs, re, cap);
        }
        for (k = 0, rank = ~0U; k < 2; k++) /* (its rank: where it is first, about where it was made) */
            for (i = 0; i < n; i++) {
                /* a position: 2s + 2 reads in slot s, 2s + 3 writes there (so the value is there after it) */
                u32 a = rs[i] & 1 ? (rs[i] - 1) / 2 : (rs[i] - 2) / 2, z = re[i] < 2 ? 0 : (re[i] - 2) / 2;
                if (a >= nslot - 1 || z >= nslot - 1 || z < a)
                    continue;
                if (!k)
                    rank = ss[a] < rank ? ss[a] : rank;
                else
                    dwarf_var_place(byslot[sl], ss[a], se[z], e, len, rank + 1);
            }
    }
    /* a variable whose only value is a constant has it throughout (as gcc's DW_AT_const_value) */
    for (sl = 0; sl < f->nslots; sl++) {
        Ins *in;
        u8 e[12];
        u32 len = 0;
        if (!byslot[sl] || !one[sl] || one[sl] == ~0U || dwarf_var_byref(byslot[sl]))
            continue;
        in = &f->ins[one[sl]];
        if (in->op == OP_CONST) {
            u64 c = 0;
            i64 x;
            ir_is_const(f, one[sl], &c);
            x = in->ty == IT_I64 ? (i64)c : (i64)(i32)(u32)c;
            e[len++] = 0x11; /* DW_OP_consts */
            do {
                u32 byte = (u32)(x & 0x7f);
                x >>= 7;
                if ((x == 0 && !(byte & 0x40)) || (x == -1 && (byte & 0x40))) {
                    e[len++] = (u8)byte;
                    break;
                }
                e[len++] = (u8)(byte | 0x80);
            } while (1);
            e[len++] = 0x9f; /* DW_OP_stack_value */
        } else if (in->op == OP_FCONST && (in->ty == IT_F32 || in->ty == IT_F64)) {
            u32 nb = in->ty == IT_F32 ? 4 : 8, q;
            u64 bits = (u64)in->a | (nb == 8 ? (u64)in->b << 32 : 0);
            e[len++] = 0x9e; /* DW_OP_implicit_value */
            e[len++] = (u8)nb;
            for (q = 0; q < nb; q++)
                e[len++] = (u8)(bits >> 8 * q);
        }
        if (len)
            dwarf_var_place(byslot[sl], 0, moff[mf.n] - start, e, len, 0);
    }
    free(one);
    free(seen);
    free(rs);
    free(re);
    free(ss);
    free(se);
    free(byslot);
}

typedef struct SplitCp {
    u32 kind; /* SC_TAIL: at the end of block at; SC_HEAD: at its head; SC_EDGE: in the new block at; | SC_SAME */
    u32 at, d, s;
} SplitCp;
enum { SC_TAIL, SC_HEAD, SC_EDGE, SC_SAME = 0x100, SC_DEF = 0x200 };

/* With xmm16-xmm31 to hand (set per function by x64_gen): the splitting below also looks at spilled vectors, and
   at spilled xmm registers from where they are written (MCC_NOVSPLIT, MCC_NODSPLIT: not) */
static int split_vec, split_def;

/* The spilled scalar registers (cidx: each one's number among them, else NOREG) and which of them are live into
   each block: a bit set per block, *pwords words each. */
static u64 *spill_live(u32 nv0, u32 *cidx, u32 *pnc, u32 *pwords)
{
    u32 nb = mf.nblk, b, i, k, nc = 0, words;
    u64 *lin, *gen, *kill;
    int ch;
    for (i = 0; i < nv0; i++) {
        u32 l = mf.loc[i];
        cidx[i] = l != NOREG && l >= SPILL0 && (split_vec || !(mf.vclass[i] & ~(0x11 | VC_LOW))) ? nc++ : NOREG;
    }
    words = (nc + 63) / 64;
    lin = (u64 *)xmalloc(((size_t)nb * words * 3 + 1) * sizeof(u64));
    memset(lin, 0, ((size_t)nb * words * 3 + 1) * sizeof(u64));
    gen = lin + (size_t)nb * words;
    kill = gen + (size_t)nb * words;
    for (b = 0; b < nb && nc; b++) {
        MBlock *mb = &mf.blk[b];
        u64 *g = gen + (size_t)b * words, *kl = kill + (size_t)b * words;
        for (i = mb->first; i < mb->first + mb->n; i++) {
            MIns *in = &mf.ins[i];
            u32 r[3], q, c;
            r[0] = in->s0;
            r[1] = in->s1;
            r[2] = in->s2;
            for (q = 0; q < 3; q++)
                if (r[q] != NOREG && r[q] >= VREG0 && r[q] - VREG0 < nv0 && (c = cidx[r[q] - VREG0]) != NOREG &&
                    !(kl[c >> 6] >> (c & 63) & 1))
                    g[c >> 6] |= (u64)1 << (c & 63);
            if (in->d != NOREG && in->d >= VREG0 && in->d - VREG0 < nv0 && (c = cidx[in->d - VREG0]) != NOREG)
                kl[c >> 6] |= (u64)1 << (c & 63);
        }
    }
    do {
        ch = 0;
        for (b = nb; b-- > 0 && nc;) {
            MBlock *mb = &mf.blk[b];
            u64 *in = lin + (size_t)b * words, *g = gen + (size_t)b * words, *kl = kill + (size_t)b * words;
            for (i = 0; i < words; i++) {
                u64 out = 0, nw;
                for (k = 0; k < mb->nsucc; k++)
                    out |= lin[(size_t)mb->succ[k] * words + i];
                nw = g[i] | (out & ~kl[i]);
                if (nw != in[i]) {
                    in[i] = nw;
                    ch = 1;
                }
            }
        }
    } while (ch);
    *pnc = nc;
    *pwords = words;
    return lin;
}

#define SPLIT_LIVE(v, blk) (lin[(size_t)(blk) * words + (cidx[v] >> 6)] >> (cidx[v] & 63) & 1)

/* ---- reloads split off (after the loops): a spilled register read several times in a stretch of a block with no
   call and no write of it is a load at each read that cannot take a memory operand. It gets a register of its own
   for the stretch, loaded once before the first read; allocation then runs again, and if that one is spilled too
   it is the old slot under another name. Straight-line float code that keeps more than 13 values alive (ufsm's
   fit_vox2: 8 corners' weights and gradients across the calls of its terms) read each of them back again and
   again. MCC_NORSPLIT: off.
   split_def: the same from where a spilled xmm register is written, if it is read before the next call or the
   block's end: a register of its own from the write to the last such read, and a copy to the old one after the
   write if that is still wanted later (the store it was anyway). A value computed, used, and then kept across a
   call was stored and at once loaded again. If the new one is spilled too, it is the old one's slot and nothing
   changed. */
static int split_reloads(void)
{
    u32 nb = mf.nblk, nv0 = mf.nvreg, b, i, k, nc = 0, words, nsp = 0, nn, at;
    u32 *cidx, *first, *cnt, *nonf, *last, *open, *defat, nopen, *ihead, *cnext, cap = 64, ncp = 0;
    SplitCp *cp;
    u64 *lin;
    MIns *ni;
    u32 *nloc;
    int mode = getenv("MCC_RSPLIT") ? atoi(getenv("MCC_RSPLIT")) : 3; /* (1: also one such read of three; 2: any two reads) */
    if (!mf.nspill)
        return 0;
    cidx = (u32 *)xmalloc((nv0 + 1) * sizeof(u32));
    lin = spill_live(nv0, cidx, &nc, &words);
    if (!nc) {
        free(cidx);
        free(lin);
        return 0;
    }
    first = (u32 *)xmalloc((size_t)nc * 6 * sizeof(u32));
    cnt = first + nc;
    nonf = cnt + nc;
    last = nonf + nc;
    open = last + nc;
    defat = open + nc; /* the instruction that wrote the register, if the stretch begins there (else NOREG) */
    cp = (SplitCp *)xmalloc(cap * sizeof(SplitCp));
    for (k = 0; k < nc; k++) {
        cnt[k] = 0;
        defat[k] = NOREG;
    }
    for (b = 0; b < nb; b++) {
        MBlock *mb = &mf.blk[b];
        u32 end = mb->first + mb->n;
        nopen = 0;
        for (i = mb->first; i <= end; i++) {
            MIns *in = i < end ? &mf.ins[i] : 0;
            u32 r[3], q, c, dc = NOREG;
            int all = !in || (in->flags & MF_CALL) || in->op == X_ASM;
            if (in) {
                r[0] = in->s0;
                r[1] = in->s1;
                r[2] = in->s2;
                for (q = 0; q < 3 && !all; q++) {
                    if (r[q] == NOREG || r[q] < VREG0 || r[q] - VREG0 >= nv0 || (c = cidx[r[q] - VREG0]) == NOREG)
                        continue;
                    if (q && (r[q] == r[0] || (q == 2 && r[q] == r[1])))
                        continue; /* (the same register twice in one instruction: one read) */
                    if (!cnt[c]) {
                        first[c] = i;
                        nonf[c] = 0;
                        if (defat[c] == NOREG)
                            open[nopen++] = r[q] - VREG0;
                    }
                    cnt[c]++;
                    last[c] = i;
                    /* a read that can be the instruction's memory operand costs nothing as it is */
                    if (!((q == 1 && (in->op == X_ADD || in->op == X_SUB || in->op == X_IMUL || in->op == X_AND ||
                                      in->op == X_OR || in->op == X_XOR || in->op == X_CMP || in->op == X_FADD ||
                                      in->op == X_FSUB || in->op == X_FMUL || in->op == X_FDIV || in->op == X_FMAX ||
                                      in->op == X_FMIN || in->op == X_FCMP)) ||
                          (q == 0 && in->op == X_MOV) ||
                          (split_vec && in->op == X_VEX && ((q == 1 && in->w == XF_RVM) || (q == 0 && in->w == XF_RM)) &&
                           rm_mem_ok((u32)in->imm))))
                        nonf[c]++;
                }
                if (in->d != NOREG && in->d >= VREG0 && in->d - VREG0 < nv0)
                    dc = cidx[in->d - VREG0];
            }
            /* stretches that end here: all of them at a call or the block's end, a register's own where it is written */
            for (q = 0; q < nopen;) {
                u32 v = open[q], x;
                int same = 0, known = 0;
                c = cidx[v];
                if (!all && c != dc) {
                    q++;
                    continue;
                }
                open[q] = open[--nopen];
                if (defat[c] != NOREG ? cnt[c] >= 1
                                      : cnt[c] >= 2 && (mode == 2 || nonf[c] >= 2 || (nonf[c] >= 1 && cnt[c] >= 3 && mode != 3))) {
                    u32 nr = new_vreg(mf.vclass[v]);
                    /* is the old one alive after the stretch (then its slot holds the value all through)? */
                    for (x = last[c] + 1; x < end && !known; x++) {
                        MIns *y = &mf.ins[x];
                        if (y->s0 == VREG0 + v || y->s1 == VREG0 + v || y->s2 == VREG0 + v)
                            same = known = 1;
                        else if (y->d == VREG0 + v)
                            known = 1;
                    }
                    for (x = 0; x < mb->nsucc && !known; x++)
                        same |= (int)SPLIT_LIVE(v, mb->succ[x]);
                    for (x = first[c]; x <= last[c]; x++) {
                        MIns *y = &mf.ins[x];
                        if (y->s0 == VREG0 + v)
                            y->s0 = nr;
                        if (y->s1 == VREG0 + v)
                            y->s1 = nr;
                        if (y->s2 == VREG0 + v)
                            y->s2 = nr;
                    }
                    if (ncp == cap) {
                        cap *= 2;
                        cp = (SplitCp *)xrealloc(cp, cap * sizeof(SplitCp));
                    }
                    if (defat[c] != NOREG) {
                        mf.ins[defat[c]].d = nr;
                        if (same) {
                            cp[ncp].kind = SC_DEF;
                            cp[ncp].at = defat[c] + 1;
                            cp[ncp].d = VREG0 + v;
                            cp[ncp++].s = nr;
                        }
                    } else {
                        cp[ncp].kind = same ? SC_SAME : 0;
                        cp[ncp].at = first[c];
                        cp[ncp].d = nr;
                        cp[ncp++].s = VREG0 + v;
                    }
                    nsp++;
                }
                cnt[c] = 0;
                defat[c] = NOREG;
            }
            /* a stretch that begins with this instruction's write */
            if (split_def && !all && dc != NOREG && (mf.vclass[in->d - VREG0] & 1) &&
                !((in->flags & MF_SPLIT) && in->op == X_MOV && in->imm == 1)) {
                defat[dc] = i;
                cnt[dc] = 0;
                open[nopen++] = in->d - VREG0;
            }
        }
    }
    if (ncp) {
        /* the copies go in before their instructions */
        nn = mf.n + ncp;
        ni = (MIns *)xmalloc((nn + 1) * sizeof(MIns));
        nloc = opt_debug ? (u32 *)xmalloc((nn + 1) * sizeof(u32)) : 0;
        ihead = (u32 *)xmalloc((mf.n + 1 + ncp) * sizeof(u32));
        cnext = ihead + mf.n + 1;
        for (i = 0; i <= mf.n; i++)
            ihead[i] = NOREG;
        for (k = 0; k < ncp; k++) {
            cnext[k] = ihead[cp[k].at];
            ihead[cp[k].at] = k;
        }
        at = 0;
        for (b = 0; b < nb; b++) {
            MBlock *mb = &mf.blk[b];
            u32 end = mb->first + mb->n, nf = at;
            for (i = mb->first; i < end; i++) {
                for (k = ihead[i]; k != NOREG; k = cnext[k]) {
                    MIns *m2 = &ni[at];
                    memset(m2, 0, sizeof *m2);
                    m2->op = X_MOV;
                    m2->w = 1;
                    m2->flags = MF_SPLIT;
                    m2->d = cp[k].d;
                    m2->s0 = cp[k].s;
                    m2->s1 = m2->s2 = NOREG;
                    m2->imm = cp[k].kind & SC_SAME ? 1 : cp[k].kind & SC_DEF ? 2 : 0;
                    if (nloc)
                        nloc[at] = mloc[i];
                    at++;
                }
                ni[at] = mf.ins[i];
                if (nloc)
                    nloc[at] = mloc[i];
                at++;
            }
            mb->first = nf;
            mb->n = at - nf;
        }
        free(mf.ins);
        mf.ins = ni;
        mf.n = at;
        mf.cap = nn + 1;
        if (opt_debug) {
            free(mloc);
            mloc = nloc;
            capmloc = nn + 1;
        }
        free(ihead);
    }
    if (getenv("MCC_SPLITLOG") && nsp)
        fprintf(stderr, "reload split %s: %lu\n", intern_str(obj->syms[f->sym].name), (unsigned long)nsp);
    free(cp);
    free(first);
    free(cidx);
    free(lin);
    return nsp != 0;
}

/* ---- reloads split off over several blocks ----
   split_reloads looks at one block. A spilled register read once in each of several blocks that follow one another
   with no call between (the eight corners of a voxel in ufsm's warp_w4_ref, each a block of its own once its test
   is a branch: the pointers cp and w4, kept in memory across the atan2f further down, were loaded again at every
   corner) is as many loads. A region is a block without a call and the blocks, also without one, that can only be
   come to through it (every way into them is from the region); a spilled register that the region reads at least
   twice where no memory operand will do, and does not write, gets a register of its own for the region, loaded
   in the last block that every read comes through: where that block first reads it, or, if it does not (a load
   then that a way through the region with no read pays for nothing: ufsm's vllx_decode_sub_sink lost 9 G to
   them), before its branches when the region reads it six times at least (MCC_XSPLITMIN; MCC_XSPLITHEAD: never).
   If the new register is spilled too it is the old slot under another name (the copy is marked as the loops'
   are). MCC_NOXSPLIT: off. */
static int split_regions(void)
{
    u32 nb = mf.nblk, nv0 = mf.nvreg, b, i, k, nc = 0, words, nsp = 0, nn, at, q;
    u32 *cidx, *reg, *npred, *pin, *cnt, *nonf, *wr, *firstd, *touched, ntouched, *list, nlist, cap = 64, ncp = 0;
    u32 *ihead, *cnext, *nloc, *newr, *pos;
    u8 *call;
    SplitCp *cp;
    u64 *lin;
    MIns *ni;
    int anyhead;
    u32 minreads;
    u64 *dom, *rd;
    if (!mf.nspill || getenv("MCC_NOXSPLIT"))
        return 0;
    anyhead = !getenv("MCC_XSPLITHEAD");
    minreads = getenv("MCC_XSPLITMIN") ? (u32)atoi(getenv("MCC_XSPLITMIN")) : 6;
    cidx = (u32 *)xmalloc((nv0 + 1) * sizeof(u32));
    lin = spill_live(nv0, cidx, &nc, &words);
    if (!nc || nb < 3) {
        free(cidx);
        free(lin);
        return 0;
    }
    reg = (u32 *)xmalloc((size_t)nb * 5 * sizeof(u32));
    npred = reg + nb;
    pin = npred + nb;
    list = pin + nb;
    pos = list + nb;
    dom = (u64 *)xmalloc((size_t)(64 + nc) * sizeof(u64));
    rd = dom + 64;
    call = (u8 *)xmalloc(nb);
    cnt = (u32 *)xmalloc((size_t)nc * 6 * sizeof(u32));
    nonf = cnt + nc;
    wr = nonf + nc;
    firstd = wr + nc;
    touched = firstd + nc;
    newr = touched + nc;
    cp = (SplitCp *)xmalloc(cap * sizeof(SplitCp));
    for (k = 0; k < nc; k++)
        cnt[k] = nonf[k] = wr[k] = 0;
    for (b = 0; b < nb; b++) {
        MBlock *mb = &mf.blk[b];
        reg[b] = NOREG;
        npred[b] = 0;
        call[b] = 0;
        for (i = mb->first; i < mb->first + mb->n; i++)
            if ((mf.ins[i].flags & MF_CALL) || mf.ins[i].op == X_ASM)
                call[b] = 1;
    }
    for (b = 0; b < nb; b++)
        for (q = 0; q < mf.blk[b].nsucc; q++)
            npred[mf.blk[b].succ[q]]++;
    for (b = 0; b < nb; b++) {
        int grew = 1;
        if (reg[b] != NOREG || call[b])
            continue;
        /* the region of b: b, then every block all of whose predecessors are in it already */
        reg[b] = b;
        nlist = 0;
        list[nlist++] = b;
        while (grew) {
            grew = 0;
            for (k = 0; k < nb; k++)
                pin[k] = 0;
            for (k = 0; k < nlist; k++)
                for (q = 0; q < mf.blk[list[k]].nsucc; q++)
                    pin[mf.blk[list[k]].succ[q]]++;
            for (k = 0; k < nlist; k++)
                for (q = 0; q < mf.blk[list[k]].nsucc; q++) {
                    u32 x = mf.blk[list[k]].succ[q];
                    if (x != b && x != 0 && reg[x] == NOREG && !call[x] && pin[x] == npred[x] && nlist < 64) {
                        reg[x] = b;
                        list[nlist++] = x;
                        grew = 1;
                    }
                }
        }
        if (nlist < 2)
            continue;
        /* which of the region's blocks (by their place in the list, where a block comes after all that lead to it)
           every way to a block passes */
        for (k = 0; k < nlist; k++) {
            pos[list[k]] = k;
            dom[k] = ~(u64)0;
        }
        dom[0] = 1;
        for (k = 0; k < nlist; k++) {
            if (k)
                dom[k] |= (u64)1 << k;
            for (q = 0; q < mf.blk[list[k]].nsucc; q++) {
                u32 x = mf.blk[list[k]].succ[q];
                if (x != b && reg[x] == b)
                    dom[pos[x]] &= dom[k];
            }
        }
        ntouched = 0;
        for (k = 0; k < nlist; k++) {
            MBlock *mb = &mf.blk[list[k]];
            for (i = mb->first; i < mb->first + mb->n; i++) {
                MIns *in = &mf.ins[i];
                u32 r[3], c;
                r[0] = in->s0;
                r[1] = in->s1;
                r[2] = in->s2;
                for (q = 0; q < 3; q++) {
                    if (r[q] == NOREG || r[q] < VREG0 || r[q] - VREG0 >= nv0 || (c = cidx[r[q] - VREG0]) == NOREG)
                        continue;
                    if (q && (r[q] == r[0] || (q == 2 && r[q] == r[1])))
                        continue;
                    if (!cnt[c] && !wr[c]) {
                        touched[ntouched++] = r[q] - VREG0;
                        rd[c] = ~(u64)0;
                    }
                    rd[c] &= dom[k];
                    cnt[c]++;
                    if (!((q == 1 && (in->op == X_ADD || in->op == X_SUB || in->op == X_IMUL || in->op == X_AND ||
                                      in->op == X_OR || in->op == X_XOR || in->op == X_CMP || in->op == X_FADD ||
                                      in->op == X_FSUB || in->op == X_FMUL || in->op == X_FDIV || in->op == X_FMAX ||
                                      in->op == X_FMIN || in->op == X_FCMP)) ||
                          (q == 0 && in->op == X_MOV)))
                        nonf[c]++;
                }
                if (in->d != NOREG && in->d >= VREG0 && in->d - VREG0 < nv0 && (c = cidx[in->d - VREG0]) != NOREG) {
                    if (!cnt[c] && !wr[c]) {
                        touched[ntouched++] = in->d - VREG0;
                        rd[c] = ~(u64)0;
                    }
                    wr[c] = 1;
                }
            }
        }
        for (k = 0; k < ntouched; k++) {
            u32 v = touched[k], c = cidx[v];
            u32 lb = 0, fr = NOREG;
            newr[c] = NOREG;
            if (wr[c] || nonf[c] < 2 || cnt[c] < 2)
                continue;
            /* the last block all the reads come through, and its first read */
            for (q = 0; q < nlist; q++)
                if (rd[c] >> q & 1)
                    lb = q;
            lb = list[lb];
            /* (a block may end in several branches, one for each compare of a condition: what comes after the
               first of them is not on every way out) */
            for (i = mf.blk[lb].first; i < mf.blk[lb].first + mf.blk[lb].n && fr == NOREG; i++) {
                if (mf.ins[i].s0 == VREG0 + v || mf.ins[i].s1 == VREG0 + v || mf.ins[i].s2 == VREG0 + v)
                    fr = i;
                else if (mf.ins[i].op == X_JCC || mf.ins[i].op == X_JMP)
                    break;
            }
            if (fr == NOREG && i < mf.blk[lb].first + mf.blk[lb].n)
                fr = i | 0x80000000u;
            firstd[c] = fr == NOREG ? mf.blk[lb].first : fr & 0x7fffffffu;
            if ((fr != NOREG && !(fr & 0x80000000u)) || (anyhead && mf.blk[lb].n && nonf[c] >= minreads)) {
                newr[c] = new_vreg(mf.vclass[v]);
                if (ncp == cap) {
                    cap *= 2;
                    cp = (SplitCp *)xrealloc(cp, cap * sizeof(SplitCp));
                }
                cp[ncp].kind = SC_SAME;
                cp[ncp].at = firstd[c];
                cp[ncp].d = newr[c];
                cp[ncp++].s = VREG0 + v;
                nsp++;
            }
        }
        for (k = 0; k < nlist; k++) {
            MBlock *mb = &mf.blk[list[k]];
            for (i = mb->first; i < mb->first + mb->n; i++) {
                MIns *in = &mf.ins[i];
                u32 c;
                if (in->s0 != NOREG && in->s0 >= VREG0 && in->s0 - VREG0 < nv0 && (c = cidx[in->s0 - VREG0]) != NOREG && newr[c] != NOREG)
                    in->s0 = newr[c];
                if (in->s1 != NOREG && in->s1 >= VREG0 && in->s1 - VREG0 < nv0 && (c = cidx[in->s1 - VREG0]) != NOREG && newr[c] != NOREG)
                    in->s1 = newr[c];
                if (in->s2 != NOREG && in->s2 >= VREG0 && in->s2 - VREG0 < nv0 && (c = cidx[in->s2 - VREG0]) != NOREG && newr[c] != NOREG)
                    in->s2 = newr[c];
            }
        }
        for (k = 0; k < ntouched; k++) {
            u32 c = cidx[touched[k]];
            cnt[c] = nonf[c] = wr[c] = 0;
            newr[c] = NOREG;
        }
    }
    if (ncp) {
        /* the copies go in before their instructions (an empty first block has none: its copy would have no place) */
        nn = mf.n + ncp;
        ni = (MIns *)xmalloc((nn + 1) * sizeof(MIns));
        nloc = opt_debug ? (u32 *)xmalloc((nn + 1) * sizeof(u32)) : 0;
        ihead = (u32 *)xmalloc((mf.n + 1 + ncp) * sizeof(u32));
        cnext = ihead + mf.n + 1;
        for (i = 0; i <= mf.n; i++)
            ihead[i] = NOREG;
        for (k = 0; k < ncp; k++) {
            cnext[k] = ihead[cp[k].at];
            ihead[cp[k].at] = k;
        }
        at = 0;
        for (b = 0; b < nb; b++) {
            MBlock *mb = &mf.blk[b];
            u32 end = mb->first + mb->n, nf = at;
            for (i = mb->first; i < end; i++) {
                for (k = ihead[i]; k != NOREG; k = cnext[k]) {
                    MIns *m2 = &ni[at];
                    memset(m2, 0, sizeof *m2);
                    m2->op = X_MOV;
                    m2->w = 1;
                    m2->flags = MF_SPLIT;
                    m2->d = cp[k].d;
                    m2->s0 = cp[k].s;
                    m2->s1 = m2->s2 = NOREG;
                    m2->imm = 1;
                    if (nloc)
                        nloc[at] = mloc[i];
                    at++;
                }
                ni[at] = mf.ins[i];
                if (nloc)
                    nloc[at] = mloc[i];
                at++;
            }
            mb->first = nf;
            mb->n = at - nf;
        }
        free(mf.ins);
        mf.ins = ni;
        mf.n = at;
        mf.cap = nn + 1;
        if (opt_debug) {
            free(mloc);
            mloc = nloc;
            capmloc = nn + 1;
        }
        free(ihead);
    }
    if (getenv("MCC_SPLITLOG") && nsp)
        fprintf(stderr, "region split %s: %lu\n", intern_str(obj->syms[f->sym].name), (unsigned long)nsp);
    free(cp);
    free(cnt);
    free(call);
    free(reg);
    free(dom);
    free(cidx);
    free(lin);
    return nsp != 0;
}
#undef SPLIT_LIVE

/* ---- live-range splitting at loops (after a first allocation) ----
   ra.c spills a whole interval: every read of a spilled register is a load, also in the loops where it is read most.
   A spilled register that a loop reads but does not write gets a register of its own for that loop: a copy at the end
   of the loop's one entry block, the loop's reads renamed to it. Allocation then runs again; the copy, weighted by
   the loop's depth over a short interval, gets a register where the loop leaves one free. */
#define SPLIT_MAXLOOP 128
static u32 *rpo_of, *rpo_lst, *idom, split_nrpo;

static int split_dominates(u32 a, u32 b)
{
    if (rpo_of[b] == NOREG)
        return 0;
    while (b != a && b != 0)
        b = idom[b];
    return b == a;
}

static int split_loops(void)
{
    u32 nb = mf.nblk, b, k, i, *npred, *pred, *pstart, *body, *stack, sp, nsplit = 0, nback = 0, nv0 = mf.nvreg, h;
    u32 *nuse, *ndef, *cidx, nc = 0, words;
    u64 *lin;
    u8 *inb;
    int any = 0;
    if (getenv("MCC_SPLITLOG") && atoi(getenv("MCC_SPLITLOG")) == 3 && mf.nspill) {
        /* remat candidates: spilled registers whose only definition is a constant or a slot address */
        u32 *nd = (u32 *)xmalloc((mf.nvreg + 1) * sizeof(u32) * 2), *kd = nd + mf.nvreg + 1, cnt[4] = {0, 0, 0, 0}, nuse = 0;
        memset(nd, 0, (mf.nvreg + 1) * sizeof(u32) * 2);
        for (i = 0; i < mf.n; i++)
            if (mf.ins[i].d != NOREG && mf.ins[i].d >= VREG0) {
                nd[mf.ins[i].d - VREG0]++;
                kd[mf.ins[i].d - VREG0] = mf.ins[i].op;
            }
        for (i = 0; i < mf.nvreg; i++)
            if (mf.loc[i] != NOREG && mf.loc[i] >= SPILL0) {
                cnt[0]++;
                if (nd[i] == 1 && (kd[i] == X_MOVI || kd[i] == X_FMOVI))
                    cnt[1]++;
                else if (nd[i] == 1 && (kd[i] == X_SLOTADDR || kd[i] == X_LEA))
                    cnt[2]++;
            }
        (void)nuse;
        fprintf(stderr, "remat %s: spilled %lu const %lu addr %lu\n", intern_str(obj->syms[f->sym].name), (unsigned long)cnt[0],
                (unsigned long)cnt[1], (unsigned long)cnt[2]);
        free(nd);
    }
    if (nb < 2 || !mf.nspill)
        return 0;
    npred = (u32 *)xmalloc((nb + 1) * sizeof(u32) * 4);
    pstart = npred + nb + 1;
    body = pstart + nb + 1;
    stack = body + nb + 1;
    memset(npred, 0, (nb + 1) * sizeof(u32));
    for (b = 0; b < nb; b++)
        for (k = 0; k < mf.blk[b].nsucc; k++)
            npred[mf.blk[b].succ[k]]++;
    pstart[0] = 0;
    for (b = 0; b < nb; b++)
        pstart[b + 1] = pstart[b] + npred[b];
    pred = (u32 *)xmalloc((pstart[nb] + 1) * sizeof(u32));
    memset(npred, 0, nb * sizeof(u32));
    for (b = 0; b < nb; b++)
        for (k = 0; k < mf.blk[b].nsucc; k++) {
            u32 s2 = mf.blk[b].succ[k];
            pred[pstart[s2] + npred[s2]++] = b;
        }
    inb = (u8 *)xmalloc(nb);
    /* dominators (Cooper, Harvey, Kennedy) over a reverse postorder from block 0 */
    {
        u32 *it = (u32 *)xmalloc(nb * sizeof(u32)), np = 0, ch;
        rpo_of = (u32 *)xmalloc(nb * sizeof(u32) * 3);
        rpo_lst = rpo_of + nb;
        idom = rpo_lst + nb;
        memset(inb, 0, nb);
        for (b = 0; b < nb; b++)
            rpo_of[b] = NOREG, idom[b] = NOREG;
        sp = 0;
        stack[sp++] = 0;
        it[0] = 0;
        inb[0] = 1;
        while (sp) {
            u32 x = stack[sp - 1];
            if (it[x] < mf.blk[x].nsucc) {
                u32 y = mf.blk[x].succ[it[x]++];
                if (!inb[y]) {
                    inb[y] = 1;
                    it[y] = 0;
                    stack[sp++] = y;
                }
                continue;
            }
            sp--;
            rpo_lst[np++] = x;
        }
        for (k = 0; k < np / 2; k++) {
            u32 t2 = rpo_lst[k];
            rpo_lst[k] = rpo_lst[np - 1 - k];
            rpo_lst[np - 1 - k] = t2;
        }
        for (k = 0; k < np; k++)
            rpo_of[rpo_lst[k]] = k;
        split_nrpo = np;
        idom[0] = 0;
        do {
            ch = 0;
            for (k = 1; k < np; k++) {
                u32 x = rpo_lst[k], nd = NOREG, q;
                for (q = pstart[x]; q < pstart[x + 1]; q++) {
                    u32 pp = pred[q], a2, b2;
                    if (idom[pp] == NOREG)
                        continue;
                    if (nd == NOREG) {
                        nd = pp;
                        continue;
                    }
                    a2 = pp;
                    b2 = nd;
                    while (a2 != b2) {
                        while (rpo_of[a2] > rpo_of[b2])
                            a2 = idom[a2];
                        while (rpo_of[b2] > rpo_of[a2])
                            b2 = idom[b2];
                    }
                    nd = a2;
                }
                if (nd != idom[x]) {
                    idom[x] = nd;
                    ch = 1;
                }
            }
        } while (ch);
        free(it);
    }
    nuse = (u32 *)xmalloc((nv0 + 1) * 3 * sizeof(u32));
    ndef = nuse + nv0 + 1;
    cidx = ndef + nv0 + 1;
    lin = spill_live(nv0, cidx, &nc, &words);
#define SPLIT_LIVE(v, blk) (lin[(size_t)(blk) * words + (cidx[v] >> 6)] >> (cidx[v] & 63) & 1)
    {
        /* the copies to make (SplitCp), the blocks to make on the ways out of loops (their targets in es), and
           which branches go through them (rb -> rs by way of re) */
        u32 cap = 64, ncp = 0, ecap = 16, ne = 0, rcap = 16, nr2 = 0;
        SplitCp *cp = (SplitCp *)xmalloc(cap * sizeof(SplitCp));
        u32 *es = (u32 *)xmalloc(ecap * sizeof(u32)), *rb = (u32 *)xmalloc(rcap * 3 * sizeof(u32));
        u32 *order = (u32 *)xmalloc(nb * sizeof(u32) * 3), *xs = order + nb, *xe = xs + nb, no = 0, oi, nx;
        int wsplit = !getenv("MCC_NOWSPLIT");
        /* outer loops first (a loop's header comes before those of the loops inside it in reverse postorder): a
           register gets the widest loop it can be held over, and no loop inside sees it again in this round (the
           copies back on the ways out assume that). If it is spilled there too, a further round
           (MCC_SPLITROUNDS=N) looks at the loops inside: on ufsm's CPU suite that gains nothing over one. */
        for (k = 0; k < split_nrpo; k++)
            order[no++] = rpo_lst[k];
        for (oi = 0; oi < no && nc; oi++) {
            u32 nbody = 0, pre = NOREG, nout = 0, j, ok = 1, inner = 1;
            h = order[oi];
            /* back edges into h: from a block at or after it in the layout */
            sp = 0;
            memset(inb, 0, nb);
            if (rpo_of[h] == NOREG)
                continue;
            for (k = pstart[h]; k < pstart[h + 1]; k++)
                if (split_dominates(h, pred[k]))
                    stack[sp++] = pred[k];
            if (!sp)
                continue;
            inb[h] = 1;
            body[nbody++] = h;
            while (sp) {
                u32 x = stack[--sp];
                if (inb[x])
                    continue;
                inb[x] = 1;
                body[nbody++] = x;
                for (k = pstart[x]; k < pstart[x + 1]; k++)
                    if (!inb[pred[k]])
                        stack[sp++] = pred[k];
            }
            /* one way in: every block but h entered only from inside, h from inside and from one block outside that
               goes nowhere else */
            for (j = 0; j < nbody && ok; j++) {
                u32 x = body[j];
                for (k = pstart[x]; k < pstart[x + 1]; k++) {
                    if (inb[pred[k]]) {
                        if (x != h && split_dominates(x, pred[k]))
                            inner = 0; /* a loop inside this one */
                        continue;
                    }
                    if (x != h) {
                        ok = 0;
                        break;
                    }
                    pre = pred[k];
                    nout++;
                }
            }
            if (getenv("MCC_SPLITLOG") && atoi(getenv("MCC_SPLITLOG")) > 1)
                fprintf(stderr, "loop %s h%lu nbody %lu ok %d nout %lu inner %d presucc %d\n", intern_str(obj->syms[f->sym].name),
                        (unsigned long)h, (unsigned long)nbody, (int)ok, (unsigned long)nout, inner,
                        pre == NOREG ? -1 : (int)mf.blk[pre].nsucc);
            /* (an entry block that also goes elsewhere is often the test before a loop that seldom runs, a refill
               in a decoder's token loop: copies there run every time) */
            if (!ok || nout != 1 || nbody > SPLIT_MAXLOOP || mf.blk[pre].nsucc != 1)
                continue;
            if (getenv("MCC_SPLITINNER") && !inner)
                continue;
            if (getenv("MCC_SPLITMAXB") && nbody > (u32)atoi(getenv("MCC_SPLITMAXB")))
                continue;
            /* how often the loop reads and writes each register; where it leaves for */
            for (i = 0; i < nv0; i++)
                nuse[i] = ndef[i] = 0;
            nx = 0;
            for (j = 0; j < nbody; j++) {
                MBlock *mb = &mf.blk[body[j]];
                for (i = mb->first; i < mb->first + mb->n; i++) {
                    MIns *in = &mf.ins[i];
                    u32 r[3], q;
                    r[0] = in->s0;
                    r[1] = in->s1;
                    r[2] = in->s2;
                    for (q = 0; q < 3; q++)
                        if (r[q] != NOREG && r[q] >= VREG0 && r[q] - VREG0 < nv0)
                            nuse[r[q] - VREG0]++;
                    if (in->d != NOREG && in->d >= VREG0 && in->d - VREG0 < nv0)
                        ndef[in->d - VREG0]++;
                }
                for (k = 0; k < mb->nsucc; k++) {
                    u32 s2 = mb->succ[k], q;
                    if (inb[s2])
                        continue;
                    for (q = 0; q < nx && xs[q] != s2; q++)
                        ;
                    if (q == nx) {
                        xs[nx] = s2;
                        xe[nx++] = NOREG;
                    }
                }
            }
            for (i = 0; i < nv0; i++) {
                u32 nr, q, liveout = 0;
                int wr = ndef[i] != 0;
                if ((!nuse[i] && !wr) || cidx[i] == NOREG || (wr && !wsplit))
                    continue;
                for (q = 0; q < nx; q++)
                    liveout += (u32)SPLIT_LIVE(i, xs[q]);
                if (wr && !liveout && !SPLIT_LIVE(i, h))
                    continue; /* (lives inside the loop only: nothing to split off) */
                nr = new_vreg(mf.vclass[i]);
                if (ncp + nx + 1 > cap) {
                    cap = cap * 2 + nx + 1;
                    cp = (SplitCp *)xrealloc(cp, cap * sizeof(SplitCp));
                }
                if (!wr || SPLIT_LIVE(i, h)) {
                    /* the loop's own register, set on the way in. One the loop does not write that lives on after it
                       holds the same value as the old one all through: if both go to memory, one slot will do */
                    cp[ncp].kind = SC_TAIL | (!wr && liveout ? SC_SAME : 0);
                    cp[ncp].at = pre;
                    cp[ncp].d = nr;
                    cp[ncp++].s = VREG0 + i;
                }
                for (q = 0; q < nx && wr; q++) {
                    /* written in the loop: back to the old register on each way out where it is still wanted. At
                       the head of the block there if only this loop comes to it, else in a block of its own that
                       the loop's branches to it are sent through */
                    u32 s2 = xs[q], allin = 1;
                    if (!SPLIT_LIVE(i, s2))
                        continue;
                    for (k = pstart[s2]; k < pstart[s2 + 1]; k++)
                        if (!inb[pred[k]])
                            allin = 0;
                    if (!allin && xe[q] == NOREG) {
                        if (ne == ecap) {
                            ecap *= 2;
                            es = (u32 *)xrealloc(es, ecap * sizeof(u32));
                        }
                        es[ne] = s2;
                        xe[q] = ne++;
                        for (j = 0; j < nbody; j++)
                            for (k = 0; k < mf.blk[body[j]].nsucc; k++)
                                if (mf.blk[body[j]].succ[k] == s2 && !(k == 1 && mf.blk[body[j]].succ[0] == s2)) {
                                    if (nr2 == rcap) {
                                        rcap *= 2;
                                        rb = (u32 *)xrealloc(rb, rcap * 3 * sizeof(u32));
                                    }
                                    rb[nr2 * 3] = body[j];
                                    rb[nr2 * 3 + 1] = s2;
                                    rb[nr2++ * 3 + 2] = xe[q];
                                }
                    }
                    cp[ncp].kind = allin ? SC_HEAD : SC_EDGE;
                    cp[ncp].at = allin ? s2 : xe[q];
                    cp[ncp].d = VREG0 + i;
                    cp[ncp++].s = nr;
                    nback++;
                }
                nsplit++;
                for (j = 0; j < nbody; j++) {
                    MBlock *mb = &mf.blk[body[j]];
                    u32 x;
                    for (x = mb->first; x < mb->first + mb->n; x++) {
                        MIns *in = &mf.ins[x];
                        if (in->s0 == VREG0 + i)
                            in->s0 = nr;
                        if (in->s1 == VREG0 + i)
                            in->s1 = nr;
                        if (in->s2 == VREG0 + i)
                            in->s2 = nr;
                        if (in->d == VREG0 + i)
                            in->d = nr;
                    }
                }
            }
        }
        if (ncp) {
            /* The function written out again: before each block the new blocks on the ways to it (the one the
               block before falls into first; each ends with a jump unless the block follows it), the block's
               copies at its head, and those at its end before its closing jumps. Branches name blocks by their
               new numbers. */
            u32 nn = 0, cnn = mf.n + ncp + ne + nb + 1, nnb = nb + ne, *newidx, *eidx, *efirst, bn = 0, c, e, x;
            MIns *ni = (MIns *)xmalloc(cnn * sizeof(MIns));
            MBlock *nblk = (MBlock *)xmalloc((nnb + 1) * sizeof(MBlock));
            u32 *nloc = opt_debug ? (u32 *)xmalloc(cnn * sizeof(u32)) : 0;
            newidx = (u32 *)xmalloc((nb + 2 * ne + nb + 1) * sizeof(u32));
            eidx = newidx + nb;
            efirst = eidx + ne; /* per block: the new block the one before it falls into, if any */
            for (b = 0; b < nb; b++) {
                efirst[b] = NOREG;
                if (b && mf.blk[b - 1].nsucc && mf.blk[b - 1].n && mf.ins[mf.blk[b - 1].first + mf.blk[b - 1].n - 1].op != X_JMP)
                    for (k = 0; k < nr2; k++)
                        if (rb[k * 3] == b - 1 && rb[k * 3 + 1] == b)
                            efirst[b] = rb[k * 3 + 2];
            }
            for (b = 0; b < nb; b++) {
                if (efirst[b] != NOREG)
                    eidx[efirst[b]] = bn++;
                for (e = 0; e < ne; e++)
                    if (es[e] == b && e != efirst[b])
                        eidx[e] = bn++;
                newidx[b] = bn++;
            }
#define SPLIT_PUT(dd, ss, same, lc) \
    do { \
        MIns *m2 = &ni[nn]; \
        memset(m2, 0, sizeof *m2); \
        m2->op = X_MOV; \
        m2->w = 1; \
        m2->flags = MF_SPLIT; \
        m2->d = (dd); \
        m2->s0 = (ss); \
        m2->s1 = m2->s2 = NOREG; \
        m2->imm = (same); \
        if (nloc) \
            nloc[nn] = (lc); \
        nn++; \
    } while (0)
            for (b = 0; b < nb; b++) {
                MBlock ob = mf.blk[b], *mb;
                u32 end = ob.first + ob.n, tail = end, lc0 = opt_debug && ob.n ? mloc[ob.first] : 0, pass, ntail = 0, ft;
                for (pass = 0; pass < 2; pass++)
                    for (e = 0; e < ne; e++) {
                        if (es[e] != b || (pass == 0) != (e == efirst[b]))
                            continue;
                        mb = &nblk[eidx[e]];
                        mb->first = nn;
                        for (c = 0; c < ncp; c++)
                            if ((cp[c].kind & 0xff) == SC_EDGE && cp[c].at == e)
                                SPLIT_PUT(cp[c].d, cp[c].s, 0, lc0);
                        if (eidx[e] + 1 != newidx[b]) {
                            MIns *m2 = &ni[nn];
                            memset(m2, 0, sizeof *m2);
                            m2->op = X_JMP;
                            m2->d = m2->s0 = m2->s1 = m2->s2 = NOREG;
                            m2->imm = newidx[b];
                            if (nloc)
                                nloc[nn] = lc0;
                            nn++;
                        }
                        mb->n = nn - mb->first;
                        mb->nsucc = 1;
                        mb->succ[0] = newidx[b];
                        mb->succ[1] = 0;
                        mb->freq = ob.freq;
                    }
                mb = &nblk[newidx[b]];
                *mb = ob;
                mb->first = nn;
                for (c = 0; c < ncp; c++)
                    if ((cp[c].kind & 0xff) == SC_HEAD && cp[c].at == b)
                        SPLIT_PUT(cp[c].d, cp[c].s, 0, lc0);
                for (c = 0; c < ncp; c++)
                    if ((cp[c].kind & 0xff) == SC_TAIL && cp[c].at == b)
                        ntail++;
                /* before the closing jumps (a copy changes no flags) */
                while (ntail && tail > ob.first && (mf.ins[tail - 1].op == X_JMP || mf.ins[tail - 1].op == X_JCC))
                    tail--;
                for (x = ob.first; x < end; x++) {
                    if (x == tail)
                        for (c = 0; c < ncp; c++)
                            if ((cp[c].kind & 0xff) == SC_TAIL && cp[c].at == b)
                                SPLIT_PUT(cp[c].d, cp[c].s, cp[c].kind & SC_SAME ? 1 : 0, opt_debug && end > ob.first ? mloc[end - 1] : 0);
                    ni[nn] = mf.ins[x];
                    if (nloc)
                        nloc[nn] = mloc[x];
                    if (ni[nn].op == X_JMP || ni[nn].op == X_JCC) {
                        u32 tg = (u32)ni[nn].imm, to = newidx[tg];
                        for (k = 0; k < nr2; k++)
                            if (rb[k * 3] == b && rb[k * 3 + 1] == tg)
                                to = eidx[rb[k * 3 + 2]];
                        ni[nn].imm = to;
                    }
                    nn++;
                }
                if (tail == end)
                    for (c = 0; c < ncp; c++)
                        if ((cp[c].kind & 0xff) == SC_TAIL && cp[c].at == b)
                            SPLIT_PUT(cp[c].d, cp[c].s, cp[c].kind & SC_SAME ? 1 : 0, opt_debug && end > ob.first ? mloc[end - 1] : 0);
                /* a block that ran on into the next one: if something else follows it now, a jump */
                ft = NOREG;
                if (b + 1 < nb && ob.nsucc && (!ob.n || mf.ins[end - 1].op != X_JMP) &&
                    (ob.succ[0] == b + 1 || (ob.nsucc > 1 && ob.succ[1] == b + 1))) {
                    ft = newidx[b + 1];
                    for (k = 0; k < nr2; k++)
                        if (rb[k * 3] == b && rb[k * 3 + 1] == b + 1)
                            ft = eidx[rb[k * 3 + 2]];
                    if (ft != newidx[b] + 1) {
                        MIns *m2 = &ni[nn];
                        memset(m2, 0, sizeof *m2);
                        m2->op = X_JMP;
                        m2->d = m2->s0 = m2->s1 = m2->s2 = NOREG;
                        m2->imm = ft;
                        if (nloc)
                            nloc[nn] = opt_debug && end > ob.first ? mloc[end - 1] : 0;
                        nn++;
                    }
                }
                mb->n = nn - mb->first;
                for (k = 0; k < ob.nsucc; k++) {
                    u32 tg = ob.succ[k], to = newidx[tg], q;
                    for (q = 0; q < nr2; q++)
                        if (rb[q * 3] == b && rb[q * 3 + 1] == tg)
                            to = eidx[rb[q * 3 + 2]];
                    mb->succ[k] = to;
                }
            }
#undef SPLIT_PUT
            if (nn > cnn)
                die("internal: x86-64: loop splitting wrote too much in %s", f->name);
            free(mf.ins);
            mf.ins = ni;
            mf.n = nn;
            mf.cap = cnn;
            if (opt_debug) {
                free(mloc);
                mloc = nloc;
                capmloc = cnn;
            }
            if (mf.capblk < nnb) {
                mf.capblk = nnb * 2;
                mf.blk = (MBlock *)xrealloc(mf.blk, mf.capblk * sizeof(MBlock));
            }
            memcpy(mf.blk, nblk, nnb * sizeof(MBlock));
            mf.nblk = nnb;
            free(nblk);
            free(newidx);
            any = 1;
        }
        free(order);
        free(cp);
        free(es);
        free(rb);
    }
#undef SPLIT_LIVE
    if (getenv("MCC_SPLITLOG") && nsplit)
        fprintf(stderr, "split %s: %lu (%lu copies back)\n", intern_str(obj->syms[f->sym].name), (unsigned long)nsplit,
                (unsigned long)nback);
    free(npred);
    free(pred);
    free(inb);
    free(rpo_of);
    rpo_of = rpo_lst = idom = 0;
    split_nrpo = 0;
    free(nuse);
    free(lin);
    return any;
}

/* ---- xmm16-xmm31: who may be there ----
   A register that any instruction without an EVEX twin reads or writes stays below xmm16 (VC_LOW in its class):
   everything is so unless it is listed here. The scalar float instructions, the moves, loads and stores, and the
   conversions all have twins (op_rr, op_mem and vex_rr, vex_mem write them when they meet such a register); a
   VEX instruction has one if evex_form knows it, and not when a fourth register rides in its immediate byte
   (vblendvps). The legacy 128-bit vector code, the VEX gathers (three registers that must differ, a vector mask)
   and inline assembly keep to xmm0-xmm15. */
/* Caller-saved registers across calls. A value alive across a call has a callee-saved register, and the function
   saves and restores that register every time it is entered, though the call may be on a way seldom taken (a table
   grown when it is full, a recursion past the usual quick answer). When the calls are rare beside the entries, such
   values get caller-saved registers instead and are saved round each call (ra.c's cs_mode): allocated both ways,
   and kept if saving round the calls, by the blocks' guessed frequencies, costs less than the saves and restores
   it spares at entry and return. MCC_NOCSAVE: off; MCC_CSLOG: what was decided. */
static int cs_cmp(const void *a, const void *b)
{
    u32 x = *(const u32 *)a, y = *(const u32 *)b;
    return x < y ? -1 : x > y;
}

static void cs_try(const MTarget *t)
{
    static int off = -1;
    static u64 cs_margin = 100; /* per cent: the guess of the calls' cost counts for that much (MCC_CSMARGIN=N) */
    u64 callee = ~t->caller_saved & t->allocatable[0], entry, c0, c1;
    u32 k, k0 = 0, k1 = 0;
    if (off < 0) {
        off = getenv("MCC_NOCSAVE") != 0;
        if (getenv("MCC_CSMARGIN"))
            cs_margin = (u64)atoi(getenv("MCC_CSMARGIN"));
    }
    if (off || opt_level < 2 || opt_size || !mf.nblk || mf.blk[0].freq < 2 || !mf.cs_cost)
        return;
    for (k = 0; k < mf.n; k++)
        if (mf.ins[k].op == X_ASM)
            return;
    for (k = 0; k < 16; k++)
        k0 += (u32)(mf.used & callee) >> k & 1;
    if (!k0)
        return;
    entry = 2 * (u64)mf.blk[0].freq;
    c0 = mf.cs_cost;
    if (c0 >= entry * k0)
        return; /* (the calls are no rarer than that: nothing to gain) */
    mf.cs_mode = 1;
    ra_rerun(&mf, t);
    for (k = 0; k < 16; k++)
        k1 += (u32)(mf.used & callee) >> k & 1;
    c1 = mf.cs_cost;
    if (getenv("MCC_CSLOG"))
        fprintf(stderr, "csave %s: %lu callee-saved registers -> %lu, round the calls %lu against %lu at entry\n", f->name ? f->name : "?",
                (unsigned long)k0, (unsigned long)k1, (unsigned long)c1, (unsigned long)(entry * (k0 - (k1 < k0 ? k1 : k0))));
    if (k1 >= k0 || c1 * cs_margin / 100 >= entry * (k0 - k1)) {
        mf.cs_mode = 0;
        ra_rerun(&mf, t);
    }
}

static int x16_enc_ok(u32 enc)
{
    return XE_Z(enc) || evex_form(XE_MAP(enc), XE_PP(enc), XE_OPC(enc));
}

static void x16_mark(void)
{
    u32 k, q;
    for (k = 0; k < mf.n; k++) {
        MIns *i = &mf.ins[k];
        u32 r[4];
        int ok = 0;
        switch (i->op) {
        case X_MOV: case X_FMOVI: case X_LOAD: case X_STORE:
        case X_FADD: case X_FSUB: case X_FMUL: case X_FDIV: case X_FMAX: case X_FMIN: case X_FNEG:
        case X_FADDM: case X_FSUBM: case X_FMULM: case X_FDIVM:
        case X_FCMP: case X_FSEL: case X_SITOF: case X_UITOF: case X_FTOSI: case X_FTOUI: case X_FCVT: case X_BITCAST:
        case X_FUN:
        case X_YZERO: case X_YONES: case X_YSIGN: case X_YSPLAT: case X_YMOVLO: case X_KTEST:
            ok = 1;
            break;
        case X_VEX:
            ok = i->w != XF_RVMR && x16_enc_ok((u32)i->imm);
            break;
        case X_VEXM:
            ok = x16_enc_ok((u32)((u64)i->imm >> 32));
            break;
        }
        if (ok)
            continue;
        r[0] = i->d;
        r[1] = i->s0;
        r[2] = i->s1;
        r[3] = i->s2;
        for (q = 0; q < 4; q++)
            if (r[q] != NOREG && r[q] >= VREG0 && (mf.vclass[r[q] - VREG0] & 1))
                mf.vclass[r[q] - VREG0] |= VC_LOW;
    }
}

/* how many xmm-class registers the allocator sent to memory */
static u32 x16_spilled(void)
{
    u32 k, n = 0;
    for (k = 0; k < mf.nvreg; k++)
        n += (mf.vclass[k] & 1) && mf.loc[k] != NOREG && mf.loc[k] >= SPILL0;
    return n;
}

/* -Rperf: values spilled to the frame whose reads and writes are inside loops */
static u32 mir_succ(u32 b, u32 k, void *ctx)
{
    (void)ctx;
    return k < mf.blk[b - 1].nsucc ? mf.blk[b - 1].succ[k] + 1 : (u32)-1; /* (MIR blocks from 0, these from 1) */
}

static void remark_spills(void)
{
    u8 *cyc;
    u32 b, k, nsp = 0, nuse = 0, j;
    u8 *sp;
    char where[256];
    if (!mf.nblk)
        return;
    sp = (u8 *)xmalloc(mf.nvreg + 1);
    for (k = 0; k < mf.nvreg; k++)
        nsp += sp[k] = mf.loc[k] != NOREG && mf.loc[k] >= SPILL0;
    cyc = (u8 *)xmalloc(mf.nblk + 1);
    perf_cycles(mf.nblk + 1, mir_succ, 0, cyc); /* (MIR blocks are 0-based: block b is b + 1 there) */
    for (b = 0; b < mf.nblk && nsp; b++) {
        if (!cyc[b + 1])
            continue;
        for (k = mf.blk[b].first; k < mf.blk[b].first + mf.blk[b].n; k++) {
            MIns *m = &mf.ins[k];
            u32 r[4];
            r[0] = m->d, r[1] = m->s0, r[2] = m->s1, r[3] = m->s2;
            for (j = 0; j < 4; j++)
                nuse += r[j] != NOREG && r[j] >= VREG0 && r[j] - VREG0 < mf.nvreg && sp[r[j] - VREG0];
        }
    }
    if (nuse) {
        perf_loc(f, f->blk[1].first, where);
        perf_remark(intern_str(obj->syms[f->sym].name), "spill", -1, where,
                    "%lu values did not get a register and live in the frame; %lu of their reads and writes are in loops; "
                    "fix: fewer values alive at once in the hottest loop (split it in two, move what does not change out "
                    "of it, or keep fewer pointers and partial sums at a time)", (unsigned long)nsp, (unsigned long)nuse);
    }
    free(cyc);
    free(sp);
}

void x64_gen(Func *fn, Obj *o)
{
    u32 k, n, off, start, nsaved, first_rel;
    u32 *blk_off, saved_loc = ir_loc, last_loc = 0, body_at = 0;
    int has_asm = 0;

    ir_loc = 0;
    opt_finish(fn);
    f = fn;
    obj = o;
    fn_serial++;
    if (perf_remark_all())
        perf_ir_remarks(fn, o);
    if (opt_san & SAN_ADDRESS)
        asan_instrument(fn, o);
    if (getenv("MCC_DUMPIR") && strstr(intern_str(o->syms[fn->sym].name), getenv("MCC_DUMPIR")))
        ir_dump(fn); /* (debugging: the IR a function is selected from; --ir shows it before the whole-unit passes) */
    sel_loc = opt_debug ? dwarf_get_func_loc(f->sym) : 0;
    vex3 = opt_avx && !getenv("MCC_NOVEX3");
    prepare();
    select_all();
    for (k = 0; opt_no_fp && k < mf.nvreg; k++)
        if (mf.vclass[k] & 1)
            die("%s: this function needs floating or vector registers, and -mgeneral-regs-only was given", intern_str(obj->syms[f->sym].name));
    if (opt_nofpo < 0)
        opt_nofpo = opt_keep_fp || getenv("MCC_NOFPO") != 0 || (opt_san & SAN_ADDRESS) != 0; /* (ASan: its backtraces follow rbp) */
    fpo = !opt_nofpo && opt_level >= 1 && !uses_fp && !uses_alloca;
    for (k = 0; k < mf.n && fpo; k++)
        if (mf.ins[k].op == X_ASM || mf.ins[k].op == X_FRAMEADDR || mf.ins[k].op == X_ALLOCA)
            fpo = 0;
    realign = 0;
    for (k = 0; k < f->nslots && !uses_alloca && !getenv("MCC_NOREALIGN"); k++)
        if (f->slots[k].size && f->slots[k].align > 16 && f->slots[k].align > realign)
            realign = f->slots[k].align > 4096 ? 4096 : f->slots[k].align;
    for (k = 0; k < mf.n && realign; k++)
        if (mf.ins[k].op == X_ALLOCA)
            realign = 0;
    if (realign)
        fpo = 0;
    {
        MTarget t = target;
        int x16 = !opt_x64_xmm16 ? 0 : getenv("MCC_XMM16") ? atoi(getenv("MCC_XMM16")) : 1;
        u32 nsp;
        if (fpo)
            t.allocatable[0] |= BIT(RBP);
        if (x16)
            x16_mark();
        split_vec = x16 && !getenv("MCC_NOVSPLIT");
        split_def = x16 && !getenv("MCC_NODSPLIT");
        if (x16 >= 2) {
            t.allocatable[1] |= XHI_MASK;
            t.ext_first = 1;
        }
        mf.cs_mode = 0;
        ra_run(&mf, &t);
        cs_try(&t);
        if (x16 == 1 && (nsp = x16_spilled()) != 0) {
            /* xmm0-xmm12 were not enough: again with xmm16-xmm31, which the registers that may be there take first
               (the others then find room below; an EVEX encoding is two bytes longer, so only functions that spill
               pay for it). If no fewer went to memory (they live across calls, or may not be up there), once more
               with xmm16-xmm31 taken last: all as before, but the registers the splitting below makes for the
               spilled ones' stretches between calls have somewhere to go. */
            MTarget t2 = t;
            t2.allocatable[1] |= XHI_MASK;
            t2.ext_first = 1;
            ra_rerun(&mf, &t2);
            if (getenv("MCC_XMM16LOG")) {
                u32 nx = 0, nl = 0, sl = 0, sv = 0;
                for (k = 0; k < mf.nvreg; k++) {
                    int sp = (mf.vclass[k] & 1) && mf.loc[k] != NOREG && mf.loc[k] >= SPILL0;
                    nx += mf.vclass[k] & 1;
                    nl += (mf.vclass[k] & 1) && (mf.vclass[k] & VC_LOW);
                    sl += sp && (mf.vclass[k] & VC_LOW);
                    sv += sp && (mf.vclass[k] & VC_V128);
                }
                fprintf(stderr, "xmm16 %s: %lu xmm registers, %lu below xmm16 only, spilled %lu -> %lu (%lu of them below xmm16 only, %lu vectors)\n",
                        intern_str(obj->syms[f->sym].name), (unsigned long)nx, (unsigned long)nl, (unsigned long)nsp,
                        (unsigned long)x16_spilled(), (unsigned long)sl, (unsigned long)sv);
            }
            if (x16_spilled() < nsp) {
                t = t2;
            } else {
                t.allocatable[1] |= XHI_MASK;
                ra_rerun(&mf, &t);
            }
        }
        if (opt_level >= 2 && !opt_size && !getenv("MCC_NORASPLIT")) {
            int rounds = getenv("MCC_SPLITROUNDS") ? atoi(getenv("MCC_SPLITROUNDS")) : 1, r, ch = 0;
            u32 *slot_use = 0;
            for (r = 0; r < rounds && split_loops(); r++) {
                ra_rerun(&mf, &t);
                ch = 1;
            }
            if (split_regions()) {
                ra_rerun(&mf, &t);
                ch = 1;
            }
            if (!getenv("MCC_NORSPLIT") && split_reloads()) {
                ra_rerun(&mf, &t);
                ch = 1;
            }
            /* a loop's copy (of a register the loop only reads, alive after it) that did not get a register either:
               the original's slot, which holds the same value all through the loop, so the copy is no move at all */
            /* ... only where the original is its slot's one register (as the allocation left it): ra.c gives the two
               sides of a copy that are never live at once one slot, so once the original's range ends at the split
               copy, a register written in the stretch may be in that slot (a counter's next value moved back into
               it), and the copy would read that (ufsm nn_w4.cu cpu_runs: runs + a with a + 1). MCC_SLOTSHAREALL: as
               before */
            if (ch) {
                u32 v2;
                slot_use = (u32 *)xmalloc((mf.nspill + 1) * sizeof(u32));
                memset(slot_use, 0, (mf.nspill + 1) * sizeof(u32));
                for (v2 = 0; v2 < mf.nvreg; v2++)
                    if (mf.loc[v2] != NOREG && mf.loc[v2] >= SPILL0 && mf.loc[v2] - SPILL0 < mf.nspill)
                        slot_use[mf.loc[v2] - SPILL0]++;
                if (getenv("MCC_SLOTSHAREALL"))
                    for (v2 = 0; v2 <= mf.nspill; v2++)
                        slot_use[v2] = 1;
            }
#define SLOT_ALONE(l) ((l) - SPILL0 < mf.nspill && slot_use[(l) - SPILL0] == 1)
            while (ch) {
                ch = 0;
                for (k = 0; k < mf.n; k++) {
                    MIns *mi = &mf.ins[k];
                    if ((mi->flags & MF_SPLIT) && mi->op == X_MOV && mi->imm == 1 && mi->d >= VREG0 && mi->s0 != NOREG &&
                        mi->s0 >= VREG0 && mf.loc[mi->d - VREG0] >= SPILL0 && mf.loc[mi->d - VREG0] != NOREG &&
                        mf.loc[mi->s0 - VREG0] >= SPILL0 && mf.loc[mi->s0 - VREG0] != NOREG &&
                        mf.loc[mi->d - VREG0] != mf.loc[mi->s0 - VREG0] && SLOT_ALONE(mf.loc[mi->s0 - VREG0])) {
                        mf.loc[mi->d - VREG0] = mf.loc[mi->s0 - VREG0];
                        ch = 1;
                    }
                    /* and a register split off where it was written (split_def) that was spilled like the one it
                       is copied to: that one's slot, which nothing else holds between the write and the copy */
                    if ((mi->flags & MF_SPLIT) && mi->op == X_MOV && mi->imm == 2 && mi->d >= VREG0 && mi->s0 != NOREG &&
                        mi->s0 >= VREG0 && mf.loc[mi->d - VREG0] >= SPILL0 && mf.loc[mi->d - VREG0] != NOREG &&
                        mf.loc[mi->s0 - VREG0] >= SPILL0 && mf.loc[mi->s0 - VREG0] != NOREG &&
                        mf.loc[mi->d - VREG0] != mf.loc[mi->s0 - VREG0] && SLOT_ALONE(mf.loc[mi->d - VREG0])) {
                        mf.loc[mi->s0 - VREG0] = mf.loc[mi->d - VREG0];
                        ch = 1;
                    }
                }
            }
#undef SLOT_ALONE
            free(slot_use);
        }
    }

    if (perf_remark_all())
        remark_spills();
    /* The frame, from rbp downwards: saved registers, spills, slots; the
       outgoing arguments are at its bottom, where rsp points. */
    saved_regs = (mf.used | (asm_saved & target.allocatable[0])) & ~target.caller_saved & 0xffff;
    nsaved = 0;
    for (k = 0; k < 16; k++)
        nsaved += (u32)(saved_regs >> k & 1);
    spill_base = 8 * nsaved;
    /* spill slots: 8 bytes, or the width of a vector (16-aligned below rbp) */
    spill_off = (u32 *)xrealloc(spill_off, (mf.nspill + 1) * sizeof(u32));
    for (k = 0; k < mf.nspill; k++)
        spill_off[k] = 8;
    uses_ymm = 0;
    for (k = 0; k < mf.nvreg; k++) {
        u32 l = mf.loc[k];
        int vw = (mf.vclass[k] & 32) ? 64 : (mf.vclass[k] & 8) ? 32 : mf.vclass[k] & VC_V128 ? 16 : 0;
        if (vw >= 32)
            uses_ymm = 1;
        if (vw && l != NOREG && l >= SPILL0)
            spill_off[l - SPILL0] = (u32)vw;
    }
    off = spill_base;
    for (k = 0; k < mf.nspill; k++) {
        u32 sz = spill_off[k];
        off = (u32)align_up(off + sz, sz > 8 ? 16 : 8); /* (vmovups: no more is needed) */
        spill_off[k] = off;
    }
    for (k = 0; k < f->nslots; k++) {
        Slot *s = &f->slots[k];
        u32 al = s->align ? s->align : 1;
        if (!s->size)
            continue;
        if (al > (realign ? realign : 16))
            al = realign ? realign : 16;
        off = (u32)align_up(off + s->size, al);
        s->off = -(i32)off;
    }
    has_frame = off || outargs || has_calls || uses_args || uses_fp || uses_alloca || opt_keep_fp;
    frame_size = (u32)align_up(off + outargs, realign ? realign : 16);

    text = &o->sec[arm64_text_sec];
    while (text->len & 15)
        b1(0x90);
    if (o->align[arm64_text_sec] < 16)
        o->align[arm64_text_sec] = 16;
    start = (u32)text->len;
    o->syms[f->sym].sec = (u16)arm64_text_sec;
    o->syms[f->sym].kind = 1;
    o->syms[f->sym].value = start;

    first_rel = o->nrel[arm64_text_sec];
    nrow = ncfi = 0;
    if (opt_debug && dwarf_get_func_loc(f->sym)) {
        last_loc = dwarf_get_func_loc(f->sym);
        row_add(last_loc);
    }
    prologue();
    body_at = (u32)text->len;
    blk_off = (u32 *)xmalloc((mf.nblk + 1) * sizeof(u32));
    nfixups = 0;
    if (opt_debug && capmoff < mf.n + 1) {
        capmoff = mf.n + 1;
        moff = (u32 *)xrealloc(moff, capmoff * sizeof(u32));
    }
    /* by instruction, the saves of one instruction in the order they were noted: a stable sort (qsort orders the equal keys as
       the C library's qsort happens to, so mcc on glibc and mcc on its own library spilled round a call in other orders, 11-28) */
    if (mf.cs_n && !getenv("MCC_CSQSORT")) {
        u32 n = mf.cs_n / 3, a, b, t0, t1, t2;
        for (a = 1; a < n; a++) {
            t0 = mf.cs_list[3 * a], t1 = mf.cs_list[3 * a + 1], t2 = mf.cs_list[3 * a + 2];
            for (b = a; b > 0 && mf.cs_list[3 * (b - 1)] > t0; b--) {
                mf.cs_list[3 * b] = mf.cs_list[3 * (b - 1)];
                mf.cs_list[3 * b + 1] = mf.cs_list[3 * (b - 1) + 1];
                mf.cs_list[3 * b + 2] = mf.cs_list[3 * (b - 1) + 2];
            }
            mf.cs_list[3 * b] = t0, mf.cs_list[3 * b + 1] = t1, mf.cs_list[3 * b + 2] = t2;
        }
    } else if (mf.cs_n)
        qsort(mf.cs_list, mf.cs_n / 3, 3 * sizeof(u32), cs_cmp);
    br_back();
    jt_plan();
    for (k = 0; k < mf.nblk; k++) {
        MBlock *mb = &mf.blk[k];
        u32 lim = mb->first + mb->n;
        blk_off[k] = (u32)text->len;
        sp_loc = NOREG; /* a branch may come here */
        zf_end = 0xffffffffU;
        if (njtab && (jt_dead[k] || jt_of[k])) {
            /* an inner block of a switch's tree is not written; its root ends with the jump through the table */
            lim = jt_dead[k] ? mb->first : lim - jtabs[jt_of[k] - 1].ncut;
            for (n = lim; opt_debug && n < mb->first + mb->n; n++)
                moff[n] = 0xffffffffU; /* (set below: where the next instruction that is written begins) */
        }
        for (n = mb->first; n < lim; n++) {
            if (mf.ins[n].op == X_ASM)
                has_asm = 1;
            if (opt_debug) {
                moff[n] = (u32)text->len;
                if (mloc[n] && mloc[n] != last_loc) {
                    last_loc = mloc[n];
                    row_add(last_loc);
                }
            }
            ins_start = (u32)text->len;
            if (mf.cs_n && (mf.ins[n].flags & MF_CALL) && mf.ins[n].op != X_TAIL) {
                /* the caller-saved registers alive across this call: to their slots, and back after it */
                u32 lo = 0, hi = mf.cs_n / 3, c;
                EA ea;
                while (lo < hi) {
                    u32 mid = (lo + hi) / 2;
                    if (mf.cs_list[3 * mid] < n)
                        lo = mid + 1;
                    else
                        hi = mid;
                }
                for (c = lo; c < mf.cs_n / 3 && mf.cs_list[3 * c] == n; c++) {
                    ea_spill(&ea, SPILL0 + mf.cs_list[3 * c + 2]);
                    store_reg(mf.cs_list[3 * c + 1], &ea);
                }
                ins_start = (u32)text->len;
                encode(&mf.ins[n]);
                text = &o->sec[arm64_text_sec];
                for (c = lo; c < mf.cs_n / 3 && mf.cs_list[3 * c] == n; c++) {
                    ea_spill(&ea, SPILL0 + mf.cs_list[3 * c + 2]);
                    load_reg(mf.cs_list[3 * c + 1], &ea);
                }
                continue;
            }
            encode(&mf.ins[n]);
            text = &o->sec[arm64_text_sec];
        }
        if (njtab && jt_of[k] && !jt_dead[k]) {
            for (n = lim; opt_debug && n < mb->first + mb->n; n++)
                moff[n] = (u32)text->len;
            ins_start = (u32)text->len;
            jt_emit(&jtabs[jt_of[k] - 1]);
        }
    }
    if (opt_debug) {
        moff[mf.n] = (u32)text->len;
        for (n = mf.n; n-- > 0;)
            if (moff[n] == 0xffffffffU)
                moff[n] = moff[n + 1];
    }
    relax(blk_off, first_rel, has_asm);
    jt_tables(blk_off);
    o->syms[f->sym].size = text->len - start;
    if (opt_debug)
        var_places(start, body_at);
    if (opt_debug) {
        for (k = 0; k < nrow; k++)
            row_off[k] -= start;
        for (k = 0; k < ncfi; k++)
            cfi[k].off -= start;
        /* (the first instruction after the prologue: the prologue comes before any jump, so relax left it be) */
        dwarf_func(f->sym, (u32)(text->len - start), row_off, row_loc, nrow, cfi, ncfi, has_frame ? body_at - start : 0);
    }
    ir_loc = saved_loc;
    free(blk_off);
    free(layout);
    free(blk_index);
    free(uses);
    free(vuses);
    free(fused);
    free(cache_reg);
    free(cache_blk);
    fn_vex = 0; /* (whatever is written outside a function is not VEX code) */
}

/* C89 parser. There is no syntax tree: declarations build types and
   symbols, statements and expressions build IR directly. */
#include "cc.h"
#include "x86i.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NOSYM 0xffffffffU

/* attributes mcc acts on */
/* The attributes of a declaration, one bit each. The bits are counted off by the enumeration, so that two can never
   be the same one (AT_MAY_ALIAS and AT_HIDDEN were: a hidden function read memory as a may_alias type would, and a
   may_alias type made its objects hidden). */
enum {
    ATB_PACKED,
    ATB_WEAK,
    ATB_NORETURN,
    ATB_ALWAYS_INLINE,
    ATB_NOINLINE,
    ATB_USED,
    ATB_GNU_INLINE,
    ATB_TRANSPARENT,
    ATB_NAKED,
    ATB_ERROR,
    ATB_REGISTER,
    ATB_GLOBAL,
    ATB_DEVICE,
    ATB_HOST,
    ATB_SHARED,
    ATB_CONSTANT,
    ATB_GUARD,
    ATB_CTOR,
    ATB_AVX,
    ATB_MAY_ALIAS,
    ATB_AVX512,
    ATB_FPSTRICT,
    ATB_FPNOCONTRACT,
    ATB_FPFAST,
    ATB_DTOR,
    ATB_HIDDEN,
    ATB_PROTECTED,
    ATB_VISDEFAULT,
    ATB_CHECK_ASSUME,
    ATB_MSTATIC,
    ATB_NODISCARD,
    ATB_COUNT
};
typedef char at_bits_fit[ATB_COUNT <= 32 ? 1 : -1];
#define AT_PACKED ((u32)1 << ATB_PACKED)
#define AT_WEAK ((u32)1 << ATB_WEAK)
#define AT_NORETURN ((u32)1 << ATB_NORETURN)
#define AT_ALWAYS_INLINE ((u32)1 << ATB_ALWAYS_INLINE)
#define AT_NOINLINE ((u32)1 << ATB_NOINLINE)
#define AT_USED ((u32)1 << ATB_USED)
#define AT_GNU_INLINE ((u32)1 << ATB_GNU_INLINE)
#define AT_TRANSPARENT ((u32)1 << ATB_TRANSPARENT)
#define AT_NAKED ((u32)1 << ATB_NAKED)
#define AT_ERROR ((u32)1 << ATB_ERROR)
#define AT_REGISTER ((u32)1 << ATB_REGISTER) /* declared register: with a name from asm(), it is that register */
#define AT_GLOBAL ((u32)1 << ATB_GLOBAL) /* CUDA: a kernel */
#define AT_DEVICE ((u32)1 << ATB_DEVICE) /* CUDA: runs on the device */
#define AT_HOST ((u32)1 << ATB_HOST) /* CUDA: runs on the host (as well) */
#define AT_SHARED ((u32)1 << ATB_SHARED) /* CUDA: lives in the block's shared memory */
#define AT_CONSTANT ((u32)1 << ATB_CONSTANT) /* CUDA: device constant memory */
#define AT_GUARD ((u32)1 << ATB_GUARD) /* C++: a lock guard type */
#define AT_CTOR ((u32)1 << ATB_CTOR) /* called before main */
#define AT_AVX ((u32)1 << ATB_AVX) /* x86-64: target("avx2" ...): the function may use AVX */
#define AT_MAY_ALIAS ((u32)1 << ATB_MAY_ALIAS) /* may_alias: objects of the type may be read and written as other types too (Q_PUN) */
#define AT_AVX512 ((u32)1 << ATB_AVX512) /* x86-64: target("avx512f" ...): and 64-byte vectors in zmm registers */
#define AT_FPSTRICT ((u32)1 << ATB_FPSTRICT) /* optimize("no-fast-math"): the function's arithmetic is IEEE whatever the options */
#define AT_FPNOCONTRACT ((u32)1 << ATB_FPNOCONTRACT) /* optimize("fp-contract=off") */
#define AT_FPFAST ((u32)1 << ATB_FPFAST) /* optimize("fast-math" / "Ofast") */
#define AT_DTOR ((u32)1 << ATB_DTOR) /* called when the program ends (or its shared object is unloaded) */
#define AT_HIDDEN ((u32)1 << ATB_HIDDEN) /* visibility("hidden"): the symbol is this program's or shared object's own */
#define AT_PROTECTED ((u32)1 << ATB_PROTECTED) /* visibility("protected"): seen from outside, but our own references mean ours */
#define AT_VISDEFAULT ((u32)1 << ATB_VISDEFAULT) /* visibility("default"), said */
#define AT_NODISCARD ((u32)1 << ATB_NODISCARD) /* [[nodiscard]], warn_unused_result: the caller uses the value (-Wunused-result) */
#define AT_MSTATIC ((u32)1 << ATB_MSTATIC) /* [[mcc::static]] on a parameter: the function is made anew for each value of it */
#define AT_CHECK_ASSUME ((u32)1 << ATB_CHECK_ASSUME) /* [[mcc::check_assume]]: the function's assumptions are tested where they stand (-fcheck-assume) */

enum { SK_VAR, SK_TYPEDEF, SK_ENUM, SK_TEMPLATE };

struct Tmpl;

typedef struct Sym {
    u32 name;
    u8 kind;
    u8 local;     /* lives in a stack slot */
    u8 defined;
    u8 tentative;
    u8 is_static; /* internal linkage */
    u8 byref;     /* parameter passed by reference: the slot holds its address */
    u8 is_inline, is_extern;
    u8 is_tls;    /* thread-local */
    u8 ext_said;  /* C: declared at file scope with no storage class (external linkage, so no static may follow) */
    u32 aflags;   /* AT_* from attributes */
    u32 maxntid;  /* CUDA: from launch_bounds, 0 if none */
    u32 cluster;  /* CUDA: __cluster_dims__ x | y << 8 | z << 16, 0 if none */
    u32 maxnreg;  /* CUDA: __maxnreg__, 0 if none */
    u32 fmt;      /* Attr.fmt */
    u32 section, alias, asmname; /* interned strings from attributes, 0 if none */
    Type *ty;
    u32 slot;
    u32 objsym;
    i64 val; /* enumeration constant */
    u32 level;
    u32 loc;  /* where it was declared (for the notes of redeclarations) */
    struct Sym *shadow;
    struct Sym *scope_next;
    struct Sym *real;      /* block-scope declaration of a global: the global */
    struct Sym *tent_next; /* list of tentative definitions */
    /* C++ */
    u8 cv;       /* a constant known by its value: 1 an integer (val), 2 floating (fval) */
    u8 c_link;   /* a function with C linkage: its name is not mangled */
    u8 is_cx;    /* a constexpr function */
    u8 is_ctmpl; /* SK_TEMPLATE: a class template */
    double fval;
    struct Sym *over;    /* the next function or function template of the same name */
    struct Sym *cs_next; /* the next member of the same class */
    void *cls;           /* the class it is a member of */
    struct Tmpl *itm;    /* a function made from a template (or a member of a class made from one): the template */
    struct TInst *iti;   /* and its arguments */
    struct Tmpl *tmpl;   /* SK_TEMPLATE */
    Token **pdef;        /* default arguments, by parameter (0: none) */
    u32 *npdef;
    Token *body;         /* constexpr function: its tokens from '{' to '}' */
    u32 nbody;
    struct Ms *ms;       /* a function with a [[mcc::static]] parameter: its instances */
} Sym;

typedef struct Tag {
    u32 name;
    Type *ty;
    u32 level;
    u32 def_loc; /* a record: where its members are declared */
    struct Tag *shadow;
    struct Tag *scope_next;
} Tag;

typedef struct Scope {
    Sym *syms;
    Tag *tags;
    int dw; /* -g: a block of the function's body (dwarf_scope_open) */
} Scope;

typedef struct Expr {
    Type *ty;
    u32 v; /* value; address for lvalues, arrays, functions and records */
    u32 hi; /* 128-bit integers: the upper half (v is the lower) */
    u8 lval;
    u8 bitoff, bitwidth;
    u8 konst; /* an integer constant expression as the language defines it, not merely a value that folds */
} Expr;

typedef struct Label {
    u32 name;
    u32 blk;
    u32 loc;
    int defined;
    u32 index; /* its number as the value of &&label, 0 if that was never asked for */
    u32 local; /* declared by __label__: the scope level it belongs to */
    struct Label *next;
} Label;

typedef struct Case {
    i64 val, hi; /* val ... hi */
    u32 blk;
} Case;

typedef struct Switch {
    u32 first_case; /* index into cases[] */
    u32 default_blk;
    Type *ty;
    struct Switch *outer;
} Switch;

#define MAX_SCOPES 8192 /* (blocks, and each if of an "else if" chain) */

static Token tok, ptok;
static int has_ptok;
static Arena A;
static Obj *O;
static Func *F, *fn_func, *const_func;
static Sym **idents, **gsyms;
static Tag **tags;
static u32 names_cap;
static Scope scopes[MAX_SCOPES];
static u32 level;
static Type *cur_ret;
static u32 sret_slot;
static u32 cur_named_gr, cur_named_fr; /* argument registers taken by the named parameters */
static Type *va_list_type; /* Linux: the record behind __builtin_va_list */
static Label *labels;
static u32 fn_entry, fn_nlabels; /* the function being read: its first block, and the labels defined in it so far */
static u32 nlabel_index; /* labels of this function whose address was taken */
static u32 cgoto_blk, cgoto_slot; /* where every `goto *p` goes, and the slot that carries p there */
static u32 break_blk, cont_blk;
static Switch *cur_switch;
static Case *cases;
static u32 ncases, cases_cap;
static Sym *tentatives;
static int opt_dump_ir;
static u32 id_va_start, id_va_arg, id_va_end, id_nullptr, id_true, id_false;

static u32 id_template, id_typename, id_class, id_constexpr, id_namespace, id_using, id_new, id_delete, id_decltype,
    id_public, id_private, id_protected, id_static_cast, id_reinterpret_cast, id_const_cast, id_noexcept, id_throw, id_mutable,
    id_explicit, id_friend, id_virtual, id_operator, id_is_same, id_main;
static Tag *find_tag(u32 name);
static void do_cast(Expr *e, Type *t, u32 loc);
static void compound_literal(Expr *e, Type *t);
static void expr(Expr *e);
static void assign_expr(Expr *e);
static void cast_expr(Expr *e);
static void unary(Expr *e);
static Type *declspec(int *storage);
static Type *declarator(Type *base, u32 *name);
static Type *type_name(void);
static void statement(void);
static void compound(int new_scope);
static struct Label *get_label(u32 name);
static int declaration(int file_scope);
static i64 const_int_expr(void);
static Type *unqual(Type *t);
static int string_literal(Buf *b);
static void initializer_for(Expr *e, Type *t);
static void block_item(void);
static void static_init_sym(struct Sym *s);
static int atomic_able(Type *t);
static u32 atomic_call(int kind, Type *t, u32 *args, u32 nargs, int relaxed);
static u32 atomic_raw(Type *t, u32 v);
static u32 atomic_value(Type *t, u32 raw);
static void dead_expr(Expr *e);
static void dead_close(void);

static int special_convert(Expr *e, Type *to);
static int special_pair(Type *to, Type *from);
static void lambda_to_fn(Expr *e, Type *to);
static u32 load_val(Type *t, u32 addr);
static void store_val(Type *t, u32 addr, u32 v);
static u32 rt_call(const char *name, Type *ret, Type *pt, u32 arg);
static u32 new_temp(Type *t);
static int vec_mem(Type *t);
static int vec_abi(Type *t);
static int cur_fn_avx512; /* ... target("avx512...") */
static int cur_fn_avx; /* the function being read has target("avx...") */
static int lto_asm; /* -flto: the function being finished has inline assembly or is weak, so it is compiled, not saved as IR */
static u32 xi_call(const char *name, int ty, u32 a, u32 b, u32 c, u32 n);
static u32 h_round(u32 v);
int opt_avx512;        /* x86-64: -mavx512f, -march=...: 64-byte vectors are zmm registers */
int opt_f16c;          /* x86-64: -mf16c, -march=...: _Float16 converts with vcvtph2ps / vcvtps2ph */
int opt_avx;           /* x86-64: -mavx, -mavx2, -march=...: GNU vectors may be AVX registers everywhere */
static int vec_binop_x64(int op, Expr *l, Expr *r);
static int vec_ity(int mem);
static int vec_unary_x64(int op, Expr *e);
static int vec_binop_parts(int op, Expr *l, Expr *r);
static int vec_unary_parts(int op, Expr *e);
static u32 id_complex, id_float16, id_bf16, id_real, id_imag, id_alignas, id_alignas2;

/* 1: a GNU vector type, 2: a complex type, else 0 */
#define VK(t) ((t)->kind == TY_STRUCT ? (t)->canon->vkind : 0)

static const char *cur_fn_name = "";
static void nlazy_reset(void);
static u32 shared_seq, shared_gseq; /* a function's shared objects so far (shared_fn), the unit's outside functions */
static const char *shared_fn = "";
int opt_check_assume;      /* -fcheck-assume: every assumption is a test; a false one says where it stands and aborts */
static int cur_fn_chk;     /* ... in the function being read ([[mcc::check_assume]] too) */
static Buf *spell_rec;     /* next(): the tokens passed are spelled into this (an assumption's text, for its test) */
static int cur_fn_dev;  /* CUDA: the function being read is device code */
static int unit_asm;    /* the unit has assembly outside its functions (which may name any of its objects) */
/* The sums and differences of ints worked out lately, and the blocks they were worked out in: such a one
   did not wrap around where it stands (or nothing is promised), which lets an index be made wider part by
   part. Only what the folder left as it was written is noted: of a sum it put in another order nothing is
   known. */
#define NNSW 16
static u32 nsw_vals[NNSW], nsw_blks[NNSW], nsw_at;
static Func *nsw_fns[NNSW]; /* and the functions: a value's number means nothing in another */

static int is_nsw(u32 v)
{
    int k;
    for (k = 0; k < NNSW; k++)
        if (nsw_vals[k] == v && nsw_blks[k] == F->cur && nsw_fns[k] == F)
            return v != 0;
    return 0;
}

/* p + sign * size * v, the int v made wider part by part where it is a sum that did not wrap. */
static u32 add_index(u32 p, u32 v, int minus, u64 size, int depth)
{
    Ins *i = &F->ins[v];
    u64 k;
    u32 x;
    if (ir_is_const(F, v, &k)) {
        i64 off = (i64)(i32)(u32)k * (i64)size;
        return ir_ins(F, OP_ADD, IT_I64, p, ir_const(F, IT_I64, (u64)(minus ? -off : off)));
    }
    if (depth && i->ty == IT_I32 && (i->op == OP_ADD || i->op == OP_SUB) && is_nsw(v)) {
        u32 a = i->a, b = i->b;
        int sub = i->op == OP_SUB;
        p = add_index(p, a, minus, size, depth - 1);
        return add_index(p, b, minus ^ sub, size, depth - 1);
    }
    x = ir_ins(F, OP_SEXT32, IT_I64, v, 0);
    x = ir_ins(F, OP_MUL, IT_I64, x, ir_const(F, IT_I64, size));
    return ir_ins(F, minus ? OP_SUB : OP_ADD, IT_I64, p, x);
}
/* x86-64 host: (long)(a + k), where a + k was an int's sum just now (one that does not wrap): (long)a + k, so the
   constant goes into an address and (long)a is shared by the sums that differ in k alone (the eight corners of a
   cell: (size_t)(base + 1) * n), and so of any sum or difference, both parts made wider. MCC_CONVWIDEN=0: off;
   =1: only sums with a constant. */
static u32 widen_sum(u32 v, int depth)
{
    static int mode = -1;
    Ins *i = &F->ins[v];
    u64 k;
    if (mode < 0)
        mode = getenv("MCC_CONVWIDEN") ? atoi(getenv("MCC_CONVWIDEN")) : 2;
    if (mode && depth && i->ty == IT_I32 && (i->op == OP_ADD || i->op == OP_SUB) && is_nsw(v) &&
        (mode == 2 || ir_is_const(F, i->b, &k) || ir_is_const(F, i->a, &k))) {
        u32 a = i->a, b = i->b, wa, wb;
        int sub = i->op == OP_SUB;
        wa = widen_sum(a, depth - 1);
        wb = widen_sum(b, depth - 1);
        return ir_ins(F, sub ? OP_SUB : OP_ADD, IT_I64, wa, wb);
    }
    return ir_ins(F, OP_SEXT32, IT_I64, v, 0);
}
static int cur_fn_kernel; /* CUDA: and a kernel, whose code is only ever PTX */
static u32 cur_fn_maxntid; /* (a kernel's launch_bounds: its threads per block at most; 0 unknown) */
static int launch_stop; /* CUDA: reading the <<<...>>> of a kernel launch, where >> ends an expression */
static struct Launch {
    int on;
    u32 grid, block, shm, stream;
    u32 kv[7]; /* what of the launch is a constant where it is written: grid x y z, block x y z, shared bytes ... */
    u8 kmask;  /* ... bit k: kv[k] is */
    Token *xt[3]; /* the tokens of the grid, the block and the shared bytes as they are written (ms_subst reads them */
    u32 xn[3];    /* again for each instance of a kernel with a [[mcc::static]] parameter) */
} launch;
static Expr sv_val;            /* value of the last statement of a statement expression */
static int sv_pending, sv_has; /* the next statement is asked for its value; it had one */

/* ---- tokens ---- */

/* Loop conditions are parsed twice (once to guard the loop, once at its
   bottom), so their tokens are recorded and played back. */
/* Recordings nest: a loop condition can call a lambda (or a function read in place) whose body has loops of its own,
   and an initializer with an inferred type is recorded while it may do the same. rec / nrec / caprec are the
   innermost recording; the enclosing ones wait in rec_outer and are given every token too. Each recording has an
   id (rec_ids counts them); a token put back by replay() carries the last id given out (playgen), and is taken
   again only by recordings that started after it was put back: those that were running had it already. */
static Token *rec, *play;
static u32 nrec, caprec, nplay, iplay, capplay;
static u32 *playgen;
static int recording;
static u32 rec_id, rec_ids;
typedef struct RecLevel {
    Token *rec;
    u32 nrec, caprec, id;
} RecLevel;
static RecLevel rec_outer[32];
static u32 nrec_outer;

static void rec_add(Token **b, u32 *n, u32 *cap, const Token *t)
{
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 64;
        *b = (Token *)xrealloc(*b, *cap * sizeof(Token));
    }
    (*b)[(*n)++] = *t;
}

/* The token t, put back when recording id gen was the last started (0: read from the source), to every recording
   that does not have it yet. */
static void rec_put_gen(const Token *t, u32 gen)
{
    u32 k;
    if (rec_id > gen)
        rec_add(&rec, &nrec, &caprec, t);
    for (k = 0; k < nrec_outer; k++)
        if (rec_outer[k].id > gen)
            rec_add(&rec_outer[k].rec, &rec_outer[k].nrec, &rec_outer[k].caprec, t);
}

static void rec_put(const Token *t)
{
    rec_put_gen(t, 0);
}

static Token pushback;
static int has_pushback;
static u8 *ns_ids; /* C++: by identifier, whether it names a namespace */
static u32 ns_cap;

static void ns_add(u32 id)
{
    if (id >= ns_cap) {
        u32 cap = ns_cap ? ns_cap : 1024;
        while (cap <= id)
            cap *= 2;
        ns_ids = (u8 *)xrealloc(ns_ids, cap);
        memset(ns_ids + ns_cap, 0, cap - ns_cap);
        ns_cap = cap;
    }
    ns_ids[id] = 1;
}

static Token attrq[256]; /* the tokens a [[gnu::...]] attribute was turned into ([[assume(e)]]: __builtin_assume(e)) */
static u32 attrq_n, attrq_i;

static void fetch(Token *t)
{
    if (iplay < nplay) {
        *t = play[iplay];
        if (recording)
            rec_put_gen(t, playgen[iplay]);
        iplay++;
        return;
    }
    for (;;) {
        if (attrq_i < attrq_n) {
            *t = attrq[attrq_i++];
            break;
        }
        if (has_pushback) {
            *t = pushback;
            has_pushback = 0;
        } else {
            pp_next(t);
        }
        if (t->kind == T_LBRACK) { /* ([[...]] is C23's; taken in every mode, as gcc and clang do) */
            /* [[attributes]]: those written gnu::name become __attribute__((name)), the standard ones are dropped */
            pp_next(&pushback);
            if (pushback.kind == T_LBRACK) {
                int depth = 2, paren = 0, gnu = 0, any = 0, start = 1, raw = 0, ours = 0;
                u32 loc = t->loc;
                Token x;
                attrq_n = attrq_i = 0;
#define AQ(K, V) do { \
        if (attrq_n >= 250) error_at(loc, "attribute too long"); \
        memset(&x, 0, sizeof x); x.kind = (u8)(K); x.v = (V); x.loc = loc; attrq[attrq_n++] = x; \
    } while (0)
                AQ(T_IDENT, intern_cstr("__attribute__"));
                AQ(T_LPAREN, 0);
                AQ(T_LPAREN, 0);
                while (depth > 0) {
                    pp_next(t);
                    if (t->kind == T_LBRACK)
                        depth++;
                    else if (t->kind == T_RBRACK)
                        depth--;
                    else if (t->kind == T_EOF)
                        error_at(t->loc, "unterminated attribute");
                    if (depth < 2)
                        continue;
                    if (raw) {
                        if (attrq_n >= 250)
                            error_at(loc, "attribute too long");
                        attrq[attrq_n++] = *t;
                        continue;
                    }
                    if (start && !any && depth == 2 && t->kind == T_IDENT && strcmp(intern_str(t->v), "assume") == 0) {
                        /* C23 [[assume(e)]]: the statement __builtin_assume(e) (what follows it to the brackets' end) */
                        attrq_n = 0;
                        AQ(T_IDENT, intern_cstr("__builtin_assume"));
                        raw = 1;
                        any = 1;
                        continue;
                    }
                    paren += (t->kind == T_LPAREN) - (t->kind == T_RPAREN);
                    if (depth == 2 && !paren && t->kind == T_COMMA) { /* (not one between an attribute's arguments) */
                        start = 1;
                        gnu = 0;
                        continue;
                    }
                    if (start && t->kind == T_IDENT && strcmp(intern_str(t->v), "gnu") == 0) {
                        gnu = 1; /* then "::", as one token or two */
                        start = 0;
                        ours = 0;
                        continue;
                    }
                    if (start && !gnu && t->kind == T_IDENT &&
                        (strcmp(intern_str(t->v), "nodiscard") == 0 || strcmp(intern_str(t->v), "noreturn") == 0 ||
                         strcmp(intern_str(t->v), "_Noreturn") == 0 || strcmp(intern_str(t->v), "__nodiscard__") == 0 ||
                         strcmp(intern_str(t->v), "__noreturn__") == 0))
                        gnu = 1, ours = 0; /* the standard attributes mcc acts on: on as the GNU attributes of their names */
                    if (start && t->kind == T_IDENT && strcmp(intern_str(t->v), "mcc") == 0) {
                        gnu = 1; /* mcc::check_assume goes on as the attribute of that name; the others of ours are read elsewhere */
                        start = 0;
                        ours = 1;
                        continue;
                    }
                    start = 0;
                    if (gnu == 1 && (t->kind == T_COLON || t->kind == T_SCOPE))
                        continue;
                    if (gnu && ours && (t->kind == T_KEYWORD + KW_STATIC || (t->kind == T_IDENT && strcmp(intern_str(t->v), "static") == 0))) {
                        /* mcc::static: the attribute mcc_static */
                        t->kind = T_IDENT;
                        t->v = intern_cstr("mcc_static");
                    }
                    if (gnu && ours && !(t->kind == T_IDENT && (strcmp(intern_str(t->v), "check_assume") == 0 || strcmp(intern_str(t->v), "mcc_static") == 0)))
                        continue;
                    if (gnu) {
                        if (gnu == 1 && any)
                            AQ(T_COMMA, 0);
                        gnu = 2;
                        any = 1;
                        if (attrq_n >= 250)
                            error_at(loc, "attribute too long");
                        attrq[attrq_n++] = *t;
                    }
                }
                if (!raw) {
                    AQ(T_RPAREN, 0);
                    AQ(T_RPAREN, 0);
                }
#undef AQ
                if (!any)
                    attrq_n = 0;
                continue;
            }
            has_pushback = 1;
        }
        if (opt_cxx && t->kind == T_IDENT && t->v < ns_cap && ns_ids[t->v] && !has_pushback) {
            /* namespaces are not kept apart: "std::" and the like are dropped */
            pp_next(&pushback);
            if (pushback.kind == T_SCOPE)
                continue;
            has_pushback = 1;
        }
        break;
    }
    if (t->kind == T_IDENT && t->v <= KW_COUNT + 32) {
        int k = lex_keyword(t->v);
        if (k)
            t->kind = (u8)k;
    }
    if (recording)
        rec_put(t);
}

/* While a loop that is to be unrolled is read, its tokens are kept as they are passed. */
static Token *grabbed;
static u32 ngrab, capgrab;
static int grabbing;
#define UNROLL_AUTO_N 32      /* a loop unrolled unasked runs at most this often */
#define UNROLL_AUTO_SIZE 1200 /* and is at most this many tokens when unrolled */
#define UNROLL_AUTO_INS 600   /* and this many instructions, as the body is first read */
/* device code, a body that is one straight run of code: larger, as nvcc takes them. What the copies win is not the
   counter (ptxas unrolls such a loop itself) but that it is a constant in each: a small local array read at [k & 7]
   is then registers (32 rounds of 37 instructions over a record of three floats: 395 -> 270 us on sm_86, nvcc 247) */
#define UNROLL_AUTO_LINE_SIZE 4800
#define UNROLL_AUTO_LINE_INS 1500
#define UNROLL_TID_N 8        /* a loop from threadIdx (unroll_var_tid): at most this many guarded copies */
#define UNROLL_TID_PART_SIZE 2400 /* and a longer one that threads run unequally often a loop of copies of at most this many tokens
                                     a round (nwc's staging: 4 copies of 372 tokens, as nvcc makes; UNROLL_AUTO_SIZE where all run it
                                     equally often, as before) */
/* Device code: a loop that counts to a constant and is too long or too large to be unrolled whole becomes a loop of
   UNROLL_PART_FAC copies of its body (4 or 2 where 8 are more than UNROLL_AUTO_INS instructions), after the few
   single copies that make the rest a multiple, as nvcc's front end does: the counter's test and branch are paid once
   for the copies. ptxas unrolls a loop of one block by itself and leaves one with branches inside as it is (seen on
   sm_86: a loop with a break 1.23x nvcc's time, with if / else 1.19x, with a switch 1.20x).
   A body that is one straight run of code is left to ptxas unless the loop is long (UNROLL_PART_LINE instructions in
   all): 64 rounds of an integer hash it unrolls whole, and 8 copies in a loop were 1.15x that.
   MCC_NOPUNROLL: off; MCC_PUNROLL=N: N copies. */
#define UNROLL_PART_LINE 4096
#define UNROLL_PART_N 1024    /* such a loop runs at most this often */
#define UNROLL_PART_FAC 8
/* host code at -O3: loops of a few trips (for d < 3 over coordinates), so the loop around them is one block the
   vectoriser takes, and the counter is a constant in each copy */
#define UNROLL_HOST_N 16      /* (a loop over the 8 corners of a cell, 13 neighbours) */
#define UNROLL_HOST_INS 3000  /* (8 corners x a short row loop: ufsm write_spatial_tm 1.11x, phase_blend_row 1.5x; 3000 from
                                 1200: the ten ufsm tests 1976 G -> 1960 G of instructions, 4% more code) */
#define UNROLL_HOST_LINE 1800 /* a body of straight-line code run at least 4 times: ufsm fit_vox2's 8 corners (8 x 212) */
#define UNROLL_HOST_SIZE 4800 /* tokens (a cheap first test: UNROLL_HOST_INS decides) */
static u32 au_n;
static u32 auto_n; /* loops unrolled unasked so far (debugging: MCC_AUTOMAX, MCC_AUTOLOG) */
static Sym *unroll_probe; /* C: the counter read as its constant while an unasked unroll reads the condition (C++ reads every
                             constant variable so) */
static int opt_nopunroll = -1;
static int opt_nogload;  /* MCC_NOGLOAD: a body with a load behind a test is still "one straight run" */
static int opt_notidpu;  /* MCC_NOTIDPU: a loop from threadIdx that every thread runs equally often stays a loop of one */
static u32 opt_punroll;
static u32 unroll_req; /* the for statement that follows was asked to be unrolled: so many times at most */
static u32 id_mcc_unroll;

static void next(void)
{
    if (grabbing) {
        if (ngrab == capgrab) {
            capgrab = capgrab ? capgrab * 2 : 256;
            grabbed = (Token *)xrealloc(grabbed, capgrab * sizeof(Token));
        }
        grabbed[ngrab++] = tok;
    }
    if (spell_rec) {
        if (spell_rec->len && (tok.flags & (TF_SPACE | TF_BOL)))
            buf_u8(spell_rec, ' ');
        tok_spell(&tok, spell_rec);
    }
    if (has_ptok) {
        tok = ptok;
        has_ptok = 0;
    } else {
        fetch(&tok);
    }
    ir_loc = tok.loc; /* what is made now is for this place in the source (-g) */
}

static Token *peek(void)
{
    if (!has_ptok) {
        fetch(&ptok);
        has_ptok = 1;
    }
    return &ptok;
}

/* Starts recording at the current token. */
static void rec_start(void)
{
    if (recording) {
        if (nrec_outer == sizeof rec_outer / sizeof rec_outer[0])
            error_at(tok.loc, "loops and inferred types nested too deeply");
        rec_outer[nrec_outer].rec = rec;
        rec_outer[nrec_outer].nrec = nrec;
        rec_outer[nrec_outer].caprec = caprec;
        rec_outer[nrec_outer++].id = rec_id;
        rec = 0;
        caprec = 0;
    }
    nrec = 0;
    rec_id = ++rec_ids;
    /* the current token (and the one looked at) were read before: the enclosing recordings have them */
    rec_add(&rec, &nrec, &caprec, &tok);
    if (has_ptok)
        rec_add(&rec, &nrec, &caprec, &ptok);
    recording = 1;
}

/* Stops recording and returns a copy of the first n recorded tokens. */
static Token *rec_stop(u32 n)
{
    Token *t = (Token *)arena_alloc(&A, (n ? n : 1) * sizeof(Token));
    memcpy(t, rec, n * sizeof(Token));
    if (nrec_outer) {
        free(rec);
        nrec_outer--;
        rec = rec_outer[nrec_outer].rec;
        nrec = rec_outer[nrec_outer].nrec;
        caprec = rec_outer[nrec_outer].caprec;
        rec_id = rec_outer[nrec_outer].id;
    } else {
        recording = 0;
        rec_id = 0;
    }
    return t;
}

/* Makes the n tokens at t the next ones read; the current token follows them. */
static void replay(const Token *t, u32 n)
{
    u32 rest = nplay - iplay, need = n + 2 + rest, k = 0, j;
    Token *b = (Token *)xmalloc(need * sizeof(Token));
    u32 *g = (u32 *)xmalloc((need ? need : 1) * sizeof(u32));
    memcpy(b, t, n * sizeof(Token));
    k = n;
    b[k++] = tok;
    if (has_ptok)
        b[k++] = ptok;
    /* what is put back here is not new to the recordings running now (a second reading of a recording
       will be given these again); recordings started later take it */
    for (j = 0; j < k; j++)
        g[j] = rec_ids;
    if (rest)
        memcpy(b + k, play + iplay, rest * sizeof(Token));
    if (rest)
        memcpy(g + k, playgen + iplay, rest * sizeof(u32));
    k += rest;
    free(play);
    free(playgen);
    play = b;
    playgen = g;
    capplay = need;
    nplay = k;
    iplay = 0;
    has_ptok = 0;
    next();
}

/* Collects the tokens from the current one up to a ',' or ')' outside any
   brackets, which becomes the current token. */
static u32 skim(Token **out)
{
    Token *buf = 0;
    u32 n = 0, cap = 0, depth = 0;
    for (;;) {
        int k = tok.kind;
        if (k == T_EOF)
            error_at(tok.loc, "unexpected end of file");
        if (!depth && (k == T_COMMA || k == T_RPAREN || k == T_RBRACE))
            break;
        if (k == T_LPAREN || k == T_LBRACK || k == T_LBRACE)
            depth++;
        else if (k == T_RPAREN || k == T_RBRACK || k == T_RBRACE)
            depth--;
        if (n == cap) {
            cap = cap ? cap * 2 : 32;
            buf = (Token *)xrealloc(buf, cap * sizeof(Token));
        }
        buf[n++] = tok;
        next();
    }
    *out = (Token *)arena_alloc(&A, (n ? n : 1) * sizeof(Token));
    memcpy(*out, buf, n * sizeof(Token));
    free(buf);
    return n;
}

static const char *tok_text(const Token *t)
{
    static char buf[64];
    Buf b;
    size_t n;
    if (t->kind == T_EOF)
        return "end of file";
    memset(&b, 0, sizeof b);
    tok_spell(t, &b);
    n = b.len < sizeof buf - 1 ? b.len : sizeof buf - 1;
    memcpy(buf, b.p, n);
    buf[n] = 0;
    buf_free(&b);
    return buf;
}

static void expect(int kind)
{
    if (tok.kind != kind)
        error_at(tok.loc, "expected '%s' before '%s'", tok_names[kind], tok_text(&tok));
    next();
}

static int accept(int kind)
{
    if (tok.kind != kind)
        return 0;
    next();
    return 1;
}

#define KW(k) (T_KEYWORD + (k))

/* ---- scopes and symbols ---- */

static void names_reserve(u32 name)
{
    if (name >= names_cap) {
        u32 cap = names_cap ? names_cap : 4096;
        while (cap <= name)
            cap *= 2;
        idents = (Sym **)xrealloc(idents, cap * sizeof(Sym *));
        gsyms = (Sym **)xrealloc(gsyms, cap * sizeof(Sym *));
        tags = (Tag **)xrealloc(tags, cap * sizeof(Tag *));
        memset(idents + names_cap, 0, (cap - names_cap) * sizeof(Sym *));
        memset(gsyms + names_cap, 0, (cap - names_cap) * sizeof(Sym *));
        memset(tags + names_cap, 0, (cap - names_cap) * sizeof(Tag *));
        names_cap = cap;
    }
}

/* C++: while a template or a lambda is read again where it is used, the block scopes
   in (hide_lo, hide_hi] are those of the user and cannot be seen */
typedef struct Hide {
    u32 n;
    u32 lo[8], hi[8];
} Hide;

static Hide hide;

static int hidden(u32 lv)
{
    u32 k;
    for (k = 0; k < hide.n; k++)
        if (lv > hide.lo[k] && lv <= hide.hi[k])
            return 1;
    return 0;
}

static void hide_push(u32 lo, u32 hi)
{
    if (hide.n == 8)
        error_at(tok.loc, "templates and lambdas nested too deeply");
    hide.lo[hide.n] = lo;
    hide.hi[hide.n++] = hi;
}

static Sym *lookup(u32 name)
{
    Sym *s = name < names_cap ? idents[name] : 0;
    while (s && hide.n && hidden(s->level))
        s = s->shadow;
    return s;
}

static Sym *new_sym(u32 name, int kind, Type *ty)
{
    Sym *s = (Sym *)arena_alloc(&A, sizeof(Sym));
    /* (keywords of C23 that are read as names: not to be declared there) */
    if (opt_c23 && !opt_cxx && name && (name == id_true || name == id_false || name == id_nullptr || name == id_constexpr))
        error_at(tok.loc, "'%s' is a keyword in C23: it cannot be declared", intern_str(name));
    s->name = name;
    s->kind = (u8)kind;
    s->ty = ty;
    s->objsym = NOSYM;
    s->loc = tok.loc;
    return s;
}

static int binding_params; /* -g: the parameters of the function being defined are bound */
static int inl_on(void);

static Sym *bind(Sym *s)
{
    if (opt_debug && s->local && s->kind == SK_VAR && s->name && F == fn_func && !inl_on() && !s->cv)
        dwarf_var(F->sym, s->name, s->ty, s->slot, binding_params, s->byref, tok.loc);
    names_reserve(s->name);
    s->level = level;
    s->shadow = idents[s->name];
    idents[s->name] = s;
    s->scope_next = scopes[level].syms;
    scopes[level].syms = s;
    return s;
}

static u32 dw_fn_level; /* -g: the level of the parameters of the function being defined, 0 none */

static void push_scope(void)
{
    if (++level >= MAX_SCOPES)
        error_at(tok.loc, "blocks nested too deeply");
    scopes[level].syms = 0;
    scopes[level].tags = 0;
    scopes[level].dw = opt_debug && dw_fn_level && level > dw_fn_level && F == fn_func && !inl_on();
    if (scopes[level].dw)
        dwarf_scope_open(F->sym, tok.loc);
}

static void pop_scope(void)
{
    Sym *s;
    Tag *t;
    for (s = scopes[level].syms; s; s = s->scope_next)
        idents[s->name] = s->shadow;
    for (t = scopes[level].tags; t; t = t->scope_next)
        tags[t->name] = t->shadow;
    {
        Label *l;
        for (l = labels; l; l = l->next)
            if (l->local == level && l->name)
                l->name = 0; /* a local label goes out of scope */
    }
    if (scopes[level].dw)
        dwarf_scope_close(tok.loc);
    scopes[level].dw = 0;
    level--;
}

/* Records what alignment the code may assume for an object's symbol. */
static void sym_align(u32 objsym, Type *t)
{
    u32 al, n = 0;
    if (t->kind != TY_FUNC && t->kind != TY_VOID && type_complete(t))
        O->syms[objsym].dsize = type_size(t);
    while (t->kind == TY_ARRAY)
        t = t->base;
    if (t->kind == TY_FUNC || t->kind == TY_VOID || !type_complete(t))
        return;
    al = type_align(t);
    while (n < 4 && ((u32)2 << n) <= al)
        n++;
    O->syms[objsym].align = (u8)n;
}

static u32 *deferred, ndeferred, cap_deferred; /* static functions whose code has not been generated yet */

/* The object-file symbol of a global, created on first use. */
static u32 sym_obj(Sym *s)
{
    if (s->objsym == NOSYM) {
        char tmp[256];
        const char *n = intern_str(s->name);
        size_t len = intern_len(s->name);
        char *buf = len + 2 <= sizeof tmp ? tmp : (char *)xmalloc(len + 2);
        u32 lname;
        buf[0] = '_';
        memcpy(buf + 1, n, len + 1);
        /* ELF names are the C names; an asm("name") is taken as it stands */
        lname = s->asmname ? s->asmname : opt_target == TARGET_LINUX ? s->name : intern(buf, len + 1);
        /* assembly refers to the same symbols by name */
        s->objsym = obj_named_sym(O, lname);
        O->syms[s->objsym].global = (u8)!s->is_static;
        if (s->aflags & AT_WEAK)
            O->syms[s->objsym].weak = 1;
        if (s->aflags & (AT_HIDDEN | AT_PROTECTED | AT_VISDEFAULT))
            O->syms[s->objsym].hidden = (u8)(s->aflags & AT_HIDDEN ? 2 : s->aflags & AT_PROTECTED ? 3 : 4);
        if (s->aflags & AT_ERROR)
            O->syms[s->objsym].trap = 1;
        if (s->is_tls) /* (also when only declared: an -flto object names it from its IR, with no TLS relocation to say so) */
            O->syms[s->objsym].kind = 3;
        if (opt_cuda && (s->aflags & AT_CONSTANT) && s->kind == SK_VAR && s->ty && s->ty->kind != TY_FUNC)
            ptx_constant(s->objsym);
        sym_align(s->objsym, s->ty);
        if (buf != tmp)
            free(buf);
    }
    return s->objsym;
}

/* ---- attributes ---- */


typedef struct Attr {
    u32 flags;
    u32 align;   /* 0: none given */
    u32 section, alias, asmname;
    u32 mode;    /* size in bytes asked for by mode(), 0 if none */
    u32 vecsize; /* bytes asked for by vector_size(), 0 if none */
    u32 maxntid; /* CUDA, launch_bounds(): the most threads a block of the kernel is launched with */
    u32 cluster; /* CUDA, cluster_dims(): the kernel's thread-block cluster, x | y << 8 | z << 16 */
    u32 maxnreg; /* CUDA, maxnreg(): the registers a thread of the kernel gets at most */
    u32 fmt;     /* format(printf or scanf, m, n): 1 (printf) or 2 (scanf) << 16 | m << 8 | n (-Wformat) */
} Attr;

static Attr ds_attr;  /* attributes among the last declaration specifiers */
static Attr dcl_attr; /* attributes met inside declarators since it was last cleared */
static int ds_inline; /* and whether they had "inline" */
static int ds_noret;  /* and the keyword _Noreturn */
static int ds_tls;    /* or _Thread_local */

static void skip_parens(void)
{
    u32 depth = 1;
    expect(T_LPAREN);
    while (depth) {
        if (tok.kind == T_EOF)
            error_at(tok.loc, "unterminated attribute");
        if (tok.kind == T_LPAREN)
            depth++;
        else if (tok.kind == T_RPAREN)
            depth--;
        next();
    }
}

static u32 attr_string(void)
{
    Buf b;
    u32 id;
    memset(&b, 0, sizeof b);
    expect(T_LPAREN);
    if (tok.kind != T_STR)
        error_at(tok.loc, "expected a string");
    string_literal(&b);
    expect(T_RPAREN);
    id = intern((const char *)b.p, b.len - 1);
    buf_free(&b);
    return id;
}

/* Zero or more __attribute__((...)); what mcc acts on goes into *a. */
static void attributes(Attr *a)
{
    while (tok.kind == KW(KW_ATTRIBUTE)) {
        next();
        expect(T_LPAREN);
        expect(T_LPAREN);
        while (tok.kind != T_RPAREN) {
            char name[64];
            const char *n;
            size_t len;
            if (accept(T_COMMA))
                continue;
            if (tok.kind != T_IDENT && tok.kind < T_KEYWORD)
                error_at(tok.loc, "expected attribute name before '%s'", tok_text(&tok));
            n = tok.kind == T_IDENT ? intern_str(tok.v) : tok_text(&tok);
            len = strlen(n);
            if (len > 4 && n[0] == '_' && n[1] == '_' && n[len - 1] == '_' && n[len - 2] == '_') {
                n += 2;
                len -= 4;
            }
            if (len >= sizeof name)
                len = sizeof name - 1;
            memcpy(name, n, len);
            name[len] = 0;
            next();
            if (strcmp(name, "packed") == 0)
                a->flags |= AT_PACKED;
            else if (strcmp(name, "weak") == 0)
                a->flags |= AT_WEAK;
            else if (strcmp(name, "noreturn") == 0 || strcmp(name, "_Noreturn") == 0)
                a->flags |= AT_NORETURN;
            else if (strcmp(name, "warn_unused_result") == 0 || strcmp(name, "nodiscard") == 0)
                a->flags |= AT_NODISCARD;
            else if (strcmp(name, "always_inline") == 0)
                a->flags |= AT_ALWAYS_INLINE;
            else if (strcmp(name, "noinline") == 0)
                a->flags |= AT_NOINLINE;
            else if (strcmp(name, "check_assume") == 0)
                a->flags |= AT_CHECK_ASSUME;
            else if (strcmp(name, "mcc_static") == 0)
                a->flags |= AT_MSTATIC;
            else if (strcmp(name, "used") == 0)
                a->flags |= AT_USED;
            else if (strcmp(name, "constructor") == 0)
                a->flags |= AT_CTOR | AT_USED;
            else if (strcmp(name, "destructor") == 0)
                a->flags |= AT_DTOR | AT_USED;
            else if (strcmp(name, "gnu_inline") == 0)
                a->flags |= AT_GNU_INLINE;
            else if (strcmp(name, "transparent_union") == 0)
                a->flags |= AT_TRANSPARENT;
            else if (strcmp(name, "may_alias") == 0)
                a->flags |= AT_MAY_ALIAS;
            else if (strcmp(name, "naked") == 0)
                a->flags |= AT_NAKED;
            else if (strcmp(name, "error") == 0)
                a->flags |= AT_ERROR;
            else if (strcmp(name, "mcc_guard") == 0)
                a->flags |= AT_GUARD;
            else if (strcmp(name, "global") == 0)
                a->flags |= AT_GLOBAL;
            else if (strcmp(name, "device") == 0)
                a->flags |= AT_DEVICE;
            else if (strcmp(name, "host") == 0)
                a->flags |= AT_HOST;
            else if (strcmp(name, "shared") == 0)
                a->flags |= AT_SHARED;
            else if (strcmp(name, "constant") == 0)
                a->flags |= AT_CONSTANT;
            else if (strcmp(name, "format") == 0 && tok.kind == T_LPAREN) {
                /* format(printf, m, n): the m-th parameter is a format, the n-th and later what it formats */
                const char *k;
                i64 m, n2;
                next();
                k = tok.kind == T_IDENT ? intern_str(tok.v) : "";
                next();
                expect(T_COMMA);
                m = const_int_expr();
                expect(T_COMMA);
                n2 = const_int_expr();
                expect(T_RPAREN);
                if (m > 0 && m < 256 && n2 >= 0 && n2 < 256 && (strstr(k, "printf") || strstr(k, "scanf")))
                    a->fmt = (u32)(strstr(k, "scanf") ? 2 : 1) << 16 | (u32)m << 8 | (u32)n2;
                continue;
            } else if (strcmp(name, "aligned") == 0) {
                a->align = 16;
                if (accept(T_LPAREN)) {
                    i64 n2 = const_int_expr();
                    if (n2 <= 0 || (n2 & (n2 - 1)))
                        error_at(tok.loc, "alignment is not a power of two");
                    a->align = (u32)n2;
                    expect(T_RPAREN);
                }
                continue;
            } else if (strcmp(name, "vector_size") == 0) {
                expect(T_LPAREN);
                a->vecsize = (u32)const_int_expr();
                expect(T_RPAREN);
                continue;
            } else if (strcmp(name, "cluster_dims") == 0) {
                /* (x[, y[, z]]): the kernel runs in clusters of so many blocks (PTX .reqnctapercluster, sm_90 on): a
                   plain launch takes the shape from the kernel; the blocks of one cluster share their shared memory */
                u32 d[3] = {1, 1, 1}, k = 0;
                expect(T_LPAREN);
                do {
                    u32 x = (u32)const_int_expr();
                    if (k < 3)
                        d[k] = x;
                    k++;
                } while (accept(T_COMMA));
                expect(T_RPAREN);
                /* (a template's value parameter while the template itself is read stands as TP_SENT + its number: not
                   known yet, and its instance reads the attribute again with the value) */
                if (d[0] < 0x40000000UL && d[1] < 0x40000000UL && d[2] < 0x40000000UL) {
                    if (!d[0] || !d[1] || !d[2] || (u64)d[0] * d[1] * d[2] > 255)
                        error_at(tok.loc, "cluster_dims: each extent at least 1, at most 255 blocks in a cluster");
                    a->cluster = d[0] | d[1] << 8 | d[2] << 16;
                }
                continue;
            } else if (strcmp(name, "maxnreg") == 0) {
                /* (n): at most n registers a thread (PTX .maxnreg): a fixed budget, e.g. for a warp-specialised kernel
                   whose warps then move registers between them with setmaxnreg.inc / .dec */
                u32 n;
                expect(T_LPAREN);
                n = (u32)const_int_expr();
                expect(T_RPAREN);
                if (n < 0x40000000UL) {   /* (TP_SENT: a template's value parameter, read again by the instance) */
                    if (n < 1 || n > 255)
                        error_at(tok.loc, "maxnreg: 1 to 255 registers a thread");
                    a->maxnreg = n;
                }
                continue;
            } else if (strcmp(name, "launch_bounds") == 0) {
                /* (threads of a block[, blocks wanted on a processor[, at most]]): the first is a promise the
                   assembler of device code uses, to give each thread more registers */
                expect(T_LPAREN);
                a->maxntid = (u32)const_int_expr() & 0xffff;
                if (accept(T_COMMA))
                    a->maxntid |= ((u32)const_int_expr() & 0xffff) << 16; /* (kept in the upper half) */
                while (accept(T_COMMA))
                    const_int_expr();
                expect(T_RPAREN);
                continue;
            } else if (strcmp(name, "section") == 0) {
                a->section = attr_string();
                continue;
            } else if (strcmp(name, "optimize") == 0) {
                /* gcc's: of its strings, the floating-point ones are taken (a function's own FP mode) and
                   "-fno-strict-aliasing": the function's reads and writes are then all of memory that may be read and
                   written as another type (IF_PUN); the rest is advice */
                expect(T_LPAREN);
                while (tok.kind != T_RPAREN && tok.kind != T_EOF) {
                    if (tok.kind == T_STR) {
                        Buf sb;
                        const char *os;
                        memset(&sb, 0, sizeof sb);
                        string_literal(&sb);
                        os = (const char *)sb.p;
                        if (strstr(os, "no-fast-math") || strstr(os, "no-unsafe-math-optimizations"))
                            a->flags = (a->flags | AT_FPSTRICT) & ~(u32)AT_FPFAST;
                        else if (strstr(os, "fast-math") || strstr(os, "Ofast"))
                            a->flags = (a->flags | AT_FPFAST) & ~(u32)AT_FPSTRICT;
                        if (strstr(os, "fp-contract=off"))
                            a->flags |= AT_FPNOCONTRACT;
                        if (strstr(os, "no-strict-aliasing"))
                            a->flags |= AT_MAY_ALIAS;
                        buf_free(&sb);
                    } else {
                        next();
                    }
                }
                expect(T_RPAREN);
                continue;
            } else if (strcmp(name, "target") == 0) {
                {
                    const char *t = intern_str(attr_string());
                    if (strstr(t, "avx"))
                        a->flags |= AT_AVX;
                    if (strstr(t, "avx512"))
                        a->flags |= AT_AVX512;
                }
                continue;
            } else if (strcmp(name, "alias") == 0) {
                a->alias = attr_string();
                continue;
            } else if (strcmp(name, "visibility") == 0) {
                u32 visn = attr_string();
                const char *vis = visn ? intern_str(visn) : 0;
                a->flags &= ~(u32)(AT_HIDDEN | AT_PROTECTED | AT_VISDEFAULT);
                a->flags |= !vis ? 0 : strcmp(vis, "hidden") == 0 || strcmp(vis, "internal") == 0 ? AT_HIDDEN :
                            strcmp(vis, "protected") == 0 ? AT_PROTECTED : AT_VISDEFAULT;
                continue;
            } else if (strcmp(name, "mode") == 0) {
                const char *m;
                expect(T_LPAREN);
                m = tok.kind == T_IDENT ? intern_str(tok.v) : "";
                if (m[0] == '_' && m[1] == '_')
                    m += 2;
                a->mode = m[0] == 'Q' ? 1 : m[0] == 'H' ? 2 : m[0] == 'S' ? 4 : m[0] == 'T' ? 16 : 8;
                next();
                expect(T_RPAREN);
                continue;
            }
            if (tok.kind == T_LPAREN)
                skip_parens();
        }
        next();
        expect(T_RPAREN);
    }
}

/* What may follow a declarator: an assembler name and attributes. */
static void decl_suffix(Attr *a)
{
    for (;;) {
        if (tok.kind == KW(KW_ASM)) {
            next();
            a->asmname = attr_string();
        } else if (tok.kind == KW(KW_ATTRIBUTE)) {
            attributes(a);
        } else {
            break;
        }
    }
}

/* mode() and aligned() as they change a type. */
static Type *type_vector(Type *elem, u32 n, int vkind);

static Type *attr_type(Type *t, const Attr *a)
{
    if (a->mode && type_is_int(t)) {
        int uns = type_is_unsigned(t);
        switch (a->mode) {
        case 1: t = uns ? ty_uchar : ty_schar; break;
        case 2: t = uns ? ty_ushort : ty_short; break;
        case 4: t = uns ? ty_uint : ty_int; break;
        case 8: t = uns ? ty_ulong : ty_long; break;
        default: error_at(tok.loc, "128-bit integers are not supported");
        }
    }
    if (a->vecsize && !VK(t)) {
        if (!type_is_arith(t) || a->vecsize % type_size(t))
            error_at(tok.loc, "invalid vector type");
        t = type_vector(t, (u32)(a->vecsize / type_size(t)), 1);
        if (a->align)
            t = type_aligned(t, a->align); /* (a typedef may make it less aligned, as GCC lets it) */
        return t;
    }
    if (a->align)
        t = type_aligned(t, a->align);
    return t;
}

static int is_typename(const Token *t)
{
    Sym *s;
    switch (t->kind) {
    case KW(KW_VOID): case KW(KW_CHAR): case KW(KW_SHORT): case KW(KW_INT): case KW(KW_LONG):
    case KW(KW_FLOAT): case KW(KW_DOUBLE): case KW(KW_SIGNED): case KW(KW_UNSIGNED):
    case KW(KW_STRUCT): case KW(KW_UNION): case KW(KW_ENUM): case KW(KW_CONST): case KW(KW_VOLATILE):
    case KW(KW_TYPEOF): case KW(KW_BOOL): case KW(KW_INT128): case KW(KW_RESTRICT): case KW(KW_ATTRIBUTE):
    case KW(KW_AUTO_TYPE): case KW(KW_ATOMIC):
        return 1;
    case T_IDENT:
        s = lookup(t->v);
        if (!s && (t->v == id_complex || t->v == id_float16 || t->v == id_bf16 || t->v == id_alignas || t->v == id_alignas2))
            return 1;
        if (opt_cxx) {
            if (!s)
                return find_tag(t->v) || t->v == id_typename || t->v == id_decltype || t->v == id_class;
            if (s->kind == SK_TEMPLATE)
                return s->is_ctmpl;
        }
        return s && s->kind == SK_TYPEDEF;
    }
    return 0;
}

static int is_declstart(const Token *t)
{
    switch (t->kind) {
    case KW(KW_TYPEDEF): case KW(KW_EXTERN): case KW(KW_STATIC): case KW(KW_AUTO): case KW(KW_REGISTER):
    case KW(KW_INLINE): case KW(KW_NORETURN): case KW(KW_STATIC_ASSERT): case KW(KW_THREAD_LOCAL):
        return 1;
    case T_IDENT:
        if (opt_cxx && (t->v == id_constexpr || t->v == id_using) && !lookup(t->v))
            return 1;
        if (opt_c23 && t->v == id_constexpr)
            return 1;
    }
    return is_typename(t);
}

/* ---- C++: names ---- */

static int extern_c; /* inside extern "C" */
static int anon_ns;  /* inside namespace { } */

/* A template is kept as its tokens, which are read again for each set of arguments it is used with. */
#define MAX_TARGS 12

typedef struct TArg {
    Type *ty; /* a type, or 0: the value val */
    i64 val;
} TArg;

typedef struct TArgs {
    u32 n;
    TArg a[MAX_TARGS];
} TArgs;

typedef struct TParam {
    u32 name;
    u8 is_type;
    Type *vty;   /* the type of a value parameter */
    Token *def;  /* the default, if any */
    u32 ndef;
} TParam;

typedef struct TInst {
    u32 key; /* the arguments, as they are spelt in symbols */
    TArgs args;
    Sym *fn;
    Type *ty;
    u8 queued, spec;
    u8 ext; /* named by an "extern template": another unit generates it */
    struct TInst *next;
} TInst;

typedef struct Tmpl {
    u32 name;
    TParam *params;
    u32 nparams;
    Token *toks; /* the declaration after template<...> */
    Token *head; /* a function: what comes before its body, then a ';' */
    u32 ntoks;
    u32 nhead;   /* a function: the tokens before its body or its ';' */
    u8 is_class, has_body, rkind, tried;
    u32 nfparams;
    Type *pattern; /* a function's type with the parameters left open, for deduction */
    TInst *insts;
    Hide hide;
} Tmpl;

/* Members that belong to a class or an enumeration rather than to its objects: constants, types. */
typedef struct CScope {
    void *key; /* the record's type, or the enumeration's tag */
    u32 id;
    Sym *syms;
    struct CScope *next;
} CScope;

static CScope *cscopes;
static u32 cscope_seq;

static CScope *cs_get(void *key, int create)
{
    CScope *c;
    for (c = cscopes; c; c = c->next)
        if (c->key == key)
            return c;
    if (!create)
        return 0;
    c = (CScope *)arena_alloc(&A, sizeof(CScope));
    c->key = key;
    c->id = cscope_seq++;
    c->next = cscopes;
    cscopes = c;
    return c;
}

static Sym *cs_find(void *key, u32 name)
{
    CScope *c = cs_get(key, 0);
    Sym *s;
    for (s = c ? c->syms : 0; s; s = s->cs_next)
        if (s->name == name)
            return s;
    return 0;
}

static void cs_add(void *key, Sym *s)
{
    CScope *c = cs_get(key, 1);
    s->cs_next = c->syms;
    s->cls = key;
    c->syms = s;
}

static void mg_s(Buf *b, const char *s)
{
    buf_put(b, s, strlen(s));
}

static void mg_u(Buf *b, u64 n)
{
    char t[32];
    sprintf(t, "%lu", (unsigned long)n);
    mg_s(b, t);
}

/* A type as part of a symbol's name; the letters follow the usual C++ ABI where that is easy. */
static void mg_type(Buf *b, Type *t)
{
    static const char *const code[] = {"v", "b", "c", "a", "h", "s", "t", "i", "j", "l", "m", "x", "y", "n", "o",
                                       "DF16b", "Dh", "f", "d", "e"};
    u32 k;
    if (t->quals & Q_CONST)
        mg_s(b, "K");
    switch (t->kind) {
    case TY_PTR: mg_s(b, "P"); mg_type(b, t->base); return;
    case TY_REF: mg_s(b, "R"); mg_type(b, t->base); return;
    case TY_ARRAY: mg_s(b, "A"); mg_u(b, t->len); mg_s(b, "_"); mg_type(b, t->base); return;
    case TY_TPARAM: mg_s(b, "T"); mg_u(b, t->len); mg_s(b, "_"); return;
    case TY_FUNC:
        mg_s(b, "F");
        mg_type(b, t->base);
        for (k = 0; k < t->nparams; k++)
            mg_type(b, t->params[k]);
        mg_s(b, "E");
        return;
    case TY_STRUCT:
    case TY_UNION:
        if (t->canon->vkind) {
            mg_s(b, t->canon->vkind == 1 ? "Dv" : "C");
            if (t->canon->vkind == 1) {
                mg_u(b, t->canon->len);
                mg_s(b, "_");
            }
            mg_type(b, t->canon->base);
        } else if (t->canon->tag) {
            mg_u(b, intern_len(t->canon->tag));
            mg_s(b, intern_str(t->canon->tag));
        } else {
            if (!t->canon->lname) {
                /* never named: no other unit can refer to it */
                static u32 seq;
                char tmp[32];
                sprintf(tmp, "__anon%u", seq++);
                t->canon->lname = intern_cstr(tmp);
            }
            mg_u(b, intern_len(t->canon->lname));
            mg_s(b, intern_str(t->canon->lname));
        }
        return;
    }
    mg_s(b, t->kind <= TY_LDOUBLE ? code[t->kind] : "u");
}

/* ---- symbols of C++ functions as the Itanium C++ ABI writes them, which is what nvcc's kernel names are (so that nsys / ncu
   profiles of an mcc build and an nvcc build name their kernels alike): a function template's instance has its template arguments
   (a value with its type: Li4E, Ln3E, Lb1E), then its return type, then its parameters as the template declares them (T_, T0_
   for its type parameters); top-level qualifiers of parameters are left out; every type that is not a builtin one (and the
   template's name) is a candidate for substitution, written S_, S0_, S1_ ... where it comes again. In CUDA __half and
   __nv_bfloat16 are classes (6__half, 13__nv_bfloat16). Left out: namespaces, member functions (mcc's names of its own). */
#define TP_SENT 0x40000000UL /* a value parameter not yet known stands as this + its number */
typedef struct Mgx {
    Buf b;
    char **sub; /* the candidates so far, each as written without substitutions */
    u32 nsub, cap;
} Mgx;

static int mgx_builtin(Type *t)
{
    if (opt_cuda && (t->kind == TY_FLOAT16 || t->kind == TY_BF16))
        return 0;
    return t->kind <= TY_LDOUBLE;
}

static void mgx_code(Buf *b, Type *t)
{
    static const char *const code[] = {"v", "b", "c", "a", "h", "s", "t", "i", "j", "l", "m", "x", "y", "n", "o",
                                       "DF16b", "DF16_", "f", "d", "e"};
    mg_s(b, t->kind <= TY_LDOUBLE ? code[t->kind] : "i");
}

static void mgx_tparam(Buf *b, u64 k)
{
    mg_s(b, "T");
    if (k)
        mg_u(b, k - 1);
    mg_s(b, "_");
}

static void mgx_lit(Buf *b, Type *vty, i64 v)
{
    mg_s(b, "L");
    mgx_code(b, vty && vty->kind <= TY_LDOUBLE ? vty : ty_int);
    if (vty && vty->kind == TY_BOOL)
        v = v != 0;
    if (v < 0) {
        mg_s(b, "n");
        mg_u(b, (u64)-v);
    } else {
        mg_u(b, (u64)v);
    }
    mg_s(b, "E");
}

static void mgx_type(Mgx *m, Type *t, int dropq);

/* The plain spelling of a type (no substitutions): what candidates are compared by. */
static void mgx_raw(Buf *b, Type *t, int dropq)
{
    Mgx tmp;
    memset(&tmp, 0, sizeof tmp);
    mgx_type(&tmp, t, dropq);
    buf_put(b, tmp.b.p, tmp.b.len);
    buf_free(&tmp.b);
    while (tmp.nsub)
        free(tmp.sub[--tmp.nsub]);
    free(tmp.sub);
}

/* raw: a candidate written plainly; 1 and an S..._ written when it is one already */
static int mgx_sub(Mgx *m, const char *raw, u32 len)
{
    u32 k;
    char t[16];
    if (!m->cap && !m->sub)
        return 0;
    for (k = 0; k < m->nsub; k++)
        if (strlen(m->sub[k]) == len && memcmp(m->sub[k], raw, len) == 0)
            break;
    if (k == m->nsub)
        return 0;
    if (k == 0) {
        mg_s(&m->b, "S_");
        return 1;
    }
    {
        u32 n = k - 1, i = 0, j;
        char d[16];
        do {
            d[i++] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"[n % 36];
            n /= 36;
        } while (n);
        t[0] = 'S';
        for (j = 0; j < i; j++)
            t[1 + j] = d[i - 1 - j];
        t[1 + i] = '_';
        t[2 + i] = 0;
    }
    mg_s(&m->b, t);
    return 1;
}

static void mgx_add(Mgx *m, const char *raw, u32 len)
{
    char *c;
    if (!m->cap && !m->sub)
        return; /* (a plain spelling: no candidates) */
    if (m->nsub == m->cap) {
        m->cap = m->cap * 2 + 8;
        m->sub = (char **)xrealloc(m->sub, m->cap * sizeof(char *));
    }
    c = (char *)xmalloc(len + 1);
    memcpy(c, raw, len);
    c[len] = 0;
    m->sub[m->nsub++] = c;
}

static void mgx_targs(Mgx *m, Tmpl *tm, const TArgs *a)
{
    u32 k;
    mg_s(&m->b, "I");
    for (k = 0; k < a->n; k++) {
        if (a->a[k].ty)
            mgx_type(m, a->a[k].ty, 0);
        else
            mgx_lit(&m->b, tm && k < tm->nparams && tm->params[k].vty ? unqual(tm->params[k].vty) : ty_int, a->a[k].val);
    }
    mg_s(&m->b, "E");
}

static void mgx_name(Mgx *m, u32 name)
{
    mg_u(&m->b, intern_len(name));
    mg_s(&m->b, intern_str(name));
}

static void mgx_type(Mgx *m, Type *t, int dropq)
{
    int q = dropq ? 0 : t->quals & (Q_CONST | Q_VOLATILE), subs = m->sub != 0 || m->cap != 0;
    Buf raw;
    u32 k;
    if (!q && mgx_builtin(t)) {
        mgx_code(&m->b, t);
        return;
    }
    memset(&raw, 0, sizeof raw);
    if (subs) {
        mgx_raw(&raw, t, dropq);
        if (mgx_sub(m, (const char *)raw.p, raw.len)) {
            buf_free(&raw);
            return;
        }
    }
    if (q) {
        if (q & Q_VOLATILE)
            mg_s(&m->b, "V");
        if (q & Q_CONST)
            mg_s(&m->b, "K");
        mgx_type(m, t, 1);
    } else {
        switch (t->kind) {
        case TY_PTR: mg_s(&m->b, "P"); mgx_type(m, t->base, 0); break;
        case TY_REF: mg_s(&m->b, "R"); mgx_type(m, t->base, 0); break;
        case TY_ARRAY:
            mg_s(&m->b, "A");
            mg_u(&m->b, t->len);
            mg_s(&m->b, "_");
            mgx_type(m, t->base, 0);
            break;
        case TY_TPARAM: mgx_tparam(&m->b, t->len); break;
        case TY_FUNC:
            mg_s(&m->b, "F");
            mgx_type(m, t->base, 1);
            for (k = 0; k < t->nparams; k++)
                mgx_type(m, t->params[k], 1);
            if (!t->nparams)
                mg_s(&m->b, "v");
            mg_s(&m->b, "E");
            break;
        case TY_FLOAT16: mg_s(&m->b, "6__half"); break;
        case TY_BF16: mg_s(&m->b, "13__nv_bfloat16"); break;
        case TY_STRUCT:
        case TY_UNION: {
            Type *c = t->canon ? t->canon : t;
            if (c->vkind) {
                mg_s(&m->b, c->vkind == 1 ? "Dv" : "C");
                if (c->vkind == 1) {
                    mg_u(&m->b, c->len);
                    mg_s(&m->b, "_");
                }
                mgx_type(m, c->base, 0);
            } else if (c->ctm && c->cti) {
                Tmpl *tm = (Tmpl *)c->ctm;
                Buf nb;
                memset(&nb, 0, sizeof nb);
                mg_u(&nb, intern_len(tm->name));
                mg_s(&nb, intern_str(tm->name));
                if (!(subs && mgx_sub(m, (const char *)nb.p, nb.len))) {
                    buf_put(&m->b, nb.p, nb.len);
                    if (subs)
                        mgx_add(m, (const char *)nb.p, nb.len);
                }
                buf_free(&nb);
                mgx_targs(m, tm, &((TInst *)c->cti)->args);
            } else {
                if (!c->tag && !c->lname) {
                    static u32 seq;
                    char tmp[32];
                    sprintf(tmp, "__anon%u", seq++);
                    c->lname = intern_cstr(tmp);
                }
                mgx_name(m, c->tag ? c->tag : c->lname);
            }
            break;
        }
        default: mgx_code(&m->b, t); break;
        }
    }
    if (subs)
        mgx_add(m, (const char *)raw.p, raw.len);
    buf_free(&raw);
}

/* A function template's type as declared (T_ for its type parameters), when it can be had and fits the instance's. */
static Type *tmpl_pattern(Tmpl *t);
static int mgx_pat_ok(Type *p)
{
    for (; p; p = p->base) {
        if (p->kind == TY_ARRAY && p->len >= TP_SENT)
            return 0; /* (an array whose length is a value parameter: its Itanium spelling is an expression) */
        if (p->kind == TY_FUNC) {
            u32 k;
            for (k = 0; k < p->nparams; k++)
                if (!mgx_pat_ok(p->params[k]))
                    return 0;
        }
        if (p->kind != TY_PTR && p->kind != TY_REF && p->kind != TY_ARRAY && p->kind != TY_FUNC)
            break;
    }
    return 1;
}

/* The symbol of a function with C++ linkage: its name, then for a template's instance (tm, ti) its arguments and return type,
   then its parameters. */
static u32 mg_func(u32 name, Tmpl *tm, TInst *ti, Type *ft)
{
    Mgx m;
    Type *sig = ft;
    u32 k, id;
    memset(&m, 0, sizeof m);
    m.cap = 8;
    m.sub = (char **)xmalloc(m.cap * sizeof(char *));
    mg_s(&m.b, "_Z");
    mgx_name(&m, name);
    if (tm && ti) {
        Type *p;
        Buf nb;
        memset(&nb, 0, sizeof nb);
        mg_u(&nb, intern_len(name));
        mg_s(&nb, intern_str(name));
        mgx_add(&m, (const char *)nb.p, nb.len); /* the template's name */
        buf_free(&nb);
        mgx_targs(&m, tm, &ti->args);
        p = tm->head && !tm->is_class ? tmpl_pattern(tm) : 0;
        if (p && p->kind == TY_FUNC && p->nparams == ft->nparams && p->variadic == ft->variadic && mgx_pat_ok(p))
            sig = p;
        mgx_type(&m, sig->base, 1);
    }
    for (k = 0; k < sig->nparams; k++)
        mgx_type(&m, sig->params[k], 1);
    if (sig->variadic)
        mg_s(&m.b, "z");
    else if (!sig->nparams)
        mg_s(&m.b, "v");
    id = intern((const char *)m.b.p, m.b.len);
    buf_free(&m.b);
    while (m.nsub)
        free(m.sub[--m.nsub]);
    free(m.sub);
    return id;
}

/* ---- expression helpers ---- */

static void set_expr(Expr *e, Type *ty, u32 v, int lval)
{
    e->ty = ty;
    e->v = v;
    e->lval = (u8)lval;
    e->bitoff = e->bitwidth = 0;
    e->konst = 0;
    e->hi = 0;
}

static void set_int(Expr *e, Type *ty, u64 v)
{
    set_expr(e, ty, ir_const(F, type_ir(ty), v), 0);
    e->konst = 1;
}

static u32 bit_extract(Type *ty, u32 unit, int bitoff, int bitwidth)
{
    int it = type_ir(ty), bits = it == IT_I64 ? 64 : 32;
    u32 v = ir_ins(F, OP_SHL, it, unit, ir_const(F, it, (u64)(bits - bitoff - bitwidth)));
    return ir_ins(F, type_is_unsigned(ty) ? OP_SHR : OP_SAR, it, v, ir_const(F, it, (u64)(bits - bitwidth)));
}

/* Lvalue conversion and array/function decay. */
static int strlit_byte(u32 sym, i64 off, u32 *byte);

/* ---- constexpr objects (C23 6.7.1; C++ tables alike) ----
   A constexpr object is const, has an initializer made of constant expressions, and is a named constant: so is a
   member of one, and (beyond C23) an element at a constant subscript, to any depth: NET[2].ci, TRAIN.a[7]. Its bytes
   are in the unit's read-only section as soon as its declaration has been read, and a read of a scalar at a known
   place in it is the number that stands there, here in the front end: what C wants a constant for (the length of
   an array, static_assert, case, an enumerator, the width of a bit-field, another constexpr object's initializer)
   is worked out from it like from a literal. cx_objs: by object symbol, 1 for a constexpr object. */
static u8 *cx_objs;
static u32 cx_nobjs;
static u32 cx_init_name; /* the constexpr object whose initializer is being read (C), or 0 */

static void cx_mark(u32 sym)
{
    if (sym >= cx_nobjs) {
        u32 n = sym + 256;
        cx_objs = (u8 *)xrealloc(cx_objs, n);
        memset(cx_objs + cx_nobjs, 0, n - cx_nobjs);
        cx_nobjs = n;
    }
    cx_objs[sym] = 1;
}

/* the lvalue e of scalar type t is a place in a constexpr object: e becomes the value there */
static int cx_load(Expr *e, Type *t)
{
    u32 a = e->v, sym, k, sz;
    i64 at = 0;
    u64 c, bits = 0;
    const ObjSym *os;
    const u8 *p;
    if (!cx_nobjs)
        return 0;
    for (k = 0; k < 16; k++) { /* (address + constant) chains */
        const Ins *ai = &F->ins[a];
        if (ai->op != OP_ADD || ai->ty != IT_I64)
            break;
        if (ir_is_const(F, ai->b, &c))
            a = ai->a;
        else if (ir_is_const(F, ai->a, &c))
            a = ai->b;
        else
            break;
        at += (i64)c;
    }
    if (F->ins[a].op != OP_ADDR)
        return 0;
    sym = F->ins[a].a;
    at += (i64)(i32)F->ins[a].b;
    if (sym >= cx_nobjs || !cx_objs[sym])
        return 0;
    os = &O->syms[sym];
    sz = (u32)type_size(t);
    if (os->sec != SEC_CONST || sz > 8 || !(type_is_int(t) || type_is_float(t) || t->kind == TY_PTR))
        return 0;
    if (at < 0 || (u64)at + sz > os->size)
        error_at(tok.loc, "a read outside the constexpr object '%s' (%ld bytes from its start; it has %lu)",
                 os->name ? intern_str(os->name) : "", (long)at, (unsigned long)os->size);
    p = O->sec[SEC_CONST].p + os->value + (u64)at;
    for (k = 0; k < sz; k++)
        bits |= (u64)p[k] << (8 * k);
    if (type_is_float(t)) {
        if (type_ir(t) != IT_F32 && type_ir(t) != IT_F64)
            return 0;
        e->v = ir_fconst_bits(F, type_ir(t), bits);
    } else {
        if (sz < 8 && !type_is_unsigned(t) && t->kind != TY_PTR && (bits >> (8 * sz - 1)) & 1)
            bits |= ~(u64)0 << (8 * sz);
        e->v = ir_const(F, type_ir(t), bits);
        e->konst = type_is_int(t);
    }
    e->ty = unqual(t);
    return 1;
}

/* C23 6.7.1: the value of a constexpr object's initializer is the object's value, exactly: a constant, and one the
   type holds without change (no 300 for an unsigned char, no 0.1 for a float, no 2 for a bool, no 1.5 for an int);
   a pointer is null. e is the initializer before its conversion to the type to. */
static void cx_exact(const Expr *e, Type *to, u32 loc)
{
    const char *name = intern_str(cx_init_name);
    const Ins *i = &F->ins[e->v];
    u64 v = (u64)i->a | ((u64)i->b << 32), fb = 0;
    int isf = ir_is_fconst_bits(F, e->v, &fb);
    if (i->op == OP_ADDR && to->kind == TY_PTR)
        error_at(loc, "the initializer of the constexpr pointer '%s' is not null", name);
    if (i->op != OP_CONST && !isf)
        error_at(loc, "the initializer of the constexpr object '%s' is not a constant expression", name);
    if (to->kind == TY_PTR) {
        if (isf || v)
            error_at(loc, "the initializer of the constexpr pointer '%s' is not null", name);
        return;
    }
    if (type_is_int(to) && !type_is_128(to)) {
        u32 fw = (u32)type_size(e->ty) * 8, tw = (u32)type_size(to) * 8;
        int fneg, ok;
        if (isf || !type_is_int(e->ty))
            error_at(loc, "the initializer of the constexpr object '%s' is not an integer constant expression", name);
        if (type_is_128(e->ty))
            return;
        if (fw < 64)
            v &= ((u64)1 << fw) - 1;
        fneg = !type_is_unsigned(e->ty) && e->ty->kind != TY_BOOL && ((v >> (fw - 1)) & 1);
        if (fneg && fw < 64)
            v |= ~(u64)0 << fw; /* as a 64-bit two's complement number */
        if (to->kind == TY_BOOL)
            ok = v <= 1;
        else if (type_is_unsigned(to))
            ok = !fneg && (tw == 64 || v >> tw == 0);
        else if (fneg)
            ok = tw == 64 || (i64)v >= -((i64)1 << (tw - 1));
        else
            ok = v >> (tw - 1) == 0;
        if (!ok)
            error_at(loc, "the value of the initializer of the constexpr object '%s' does not fit its type (C23 allows no "
                          "change of value there)", name);
        return;
    }
    if (type_is_float(to) && (type_ir(to) == IT_F32 || type_ir(to) == IT_F64)) {
        int ok = 1;
        if (isf) {
            if (i->ty == IT_F64 && type_ir(to) == IT_F32 && !sf_isnan(fb, 1))
                ok = sf_widen(sf_narrow(fb)) == fb;
        } else if (type_is_int(e->ty) && !type_is_128(e->ty)) {
            /* an integer: its digits from the first 1 to the last must fit the mantissa */
            u32 fw = (u32)type_size(e->ty) * 8, hi = 0, lo = 0, k;
            int seen = 0;
            if (fw < 64)
                v &= ((u64)1 << fw) - 1;
            if (!type_is_unsigned(e->ty) && ((v >> (fw - 1)) & 1))
                v = (~v + 1) & (fw < 64 ? ((u64)1 << fw) - 1 : ~(u64)0);
            for (k = 0; k < 64; k++)
                if ((v >> k) & 1) {
                    hi = k;
                    if (!seen)
                        lo = k;
                    seen = 1;
                }
            ok = !v || hi - lo < (type_ir(to) == IT_F32 ? 24u : 53u);
        }
        if (!ok)
            error_at(loc, "the value of the initializer of the constexpr object '%s' does not fit its type (C23 allows no "
                          "change of value there)", name);
    }
}

/* ---- constexpr functions (cx.c works their calls out) ----
   cx_sgn: while the body of one is read, the signed sums, differences, products and negations the program wrote
   (cx.c takes an overflow in one of them for what it is). cx_pass: a call of one is being read with nothing placed,
   for cx.c to work out; cx_last_call is its instruction. cx_required: what is read is where C wants a constant. */
static u32 *cx_sgn, cx_nsgn, cx_capsgn;
static int cx_fn_parse, cx_pass, cx_required, cx_quiet;
static int cx_dead; /* an operand that is never evaluated is being read: the other arm of "1 ? x : y", the right of "0 && x" */
static int ub_on(int bit);
static void ub_check(int bit, u32 bad, int kind, int tcode, Type *t, u64 extra, u32 a, u32 b, u32 loc);
static void ub_fcast(u32 v, Type *from, Type *to, u32 loc);
static u32 cx_last_call;

static void cx_signed(u32 v)
{
    if (cx_nsgn == cx_capsgn) {
        cx_capsgn = cx_capsgn ? cx_capsgn * 2 : 64;
        cx_sgn = (u32 *)xrealloc(cx_sgn, cx_capsgn * sizeof(u32));
    }
    cx_sgn[cx_nsgn++] = v;
}

/* for cx.c: the bytes of the unit's read-only object sym, if an evaluation may read it: a constexpr object, or
   one without a name (a string literal) */
const u8 *cx_object(u32 sym, u64 *size, int *is_cx)
{
    const ObjSym *os;
    if (sym >= O->nsyms)
        return 0;
    os = &O->syms[sym];
    *is_cx = sym < cx_nobjs && cx_objs[sym];
    if (os->sec != SEC_CONST || os->kind == 1 || (!*is_cx && os->name))
        return 0;
    *size = os->size ? os->size : os->dsize;
    if (!*size || os->value + *size > O->sec[SEC_CONST].len)
        return 0;
    return O->sec[SEC_CONST].p + os->value;
}

const char *cx_sym_name(u32 sym)
{
    return sym < O->nsyms && O->syms[sym].name ? intern_str(O->syms[sym].name) : "(an object without a name)";
}

static void rvalue(Expr *e)
{
    Type *t = e->ty;
    u32 byte;
    if (t->kind == TY_ARRAY) {
        /* (C: a const array - the array member of a const structure, "const A a" with A an array type - gives a
           pointer to const elements) */
        e->ty = type_ptr(!opt_cxx && (t->quals & Q_CONST) && !(t->base->quals & Q_CONST) ? type_qual(t->base, Q_CONST) : t->base);
        e->lval = 0;
        return;
    }
    if (t->kind == TY_FUNC) {
        e->ty = type_ptr(t);
        e->lval = 0;
        return;
    }
    if (!e->lval)
        return;
    e->lval = 0;
    if (type_is_record(t))
        return;
    if (t->kind == TY_VOID)
        return;
    if (type_is_128(t))
        e->hi = ir_load(F, IT_I64, M_64, ir_ins(F, OP_ADD, IT_I64, e->v, ir_const(F, IT_I64, 8)));
    if ((t->quals & (Q_ATOMIC | Q_VOLATILE)) && !e->bitwidth && atomic_able(t) && ((t->quals & Q_ATOMIC) || !opt_cxx)) {
        /* a volatile object is read like an atomic one with no ordering asked: a plain load, but one
           the optimiser cannot move, merge or drop */
        e->v = atomic_value(t, atomic_call(ATOM_LOAD, t, &e->v, 1, !(t->quals & Q_ATOMIC)));
        e->ty = unqual(t);
        return;
    }
    if (type_size(t) == 1 && F->ins[e->v].op == OP_ADDR && strlit_byte(F->ins[e->v].a, (i64)(i32)F->ins[e->v].b, &byte)) {
        e->v = ir_const(F, type_ir(t), !type_is_unsigned(t) ? (u64)(i64)(signed char)byte : byte);
        e->ty = unqual(t);
        return;
    }
    if (!e->bitwidth && cx_load(e, t))
        return;
    e->v = load_val(t, e->v);
    if (t->kind == TY_BOOL && !e->bitwidth && ub_on(SAN_BOOL))
        ub_check(SAN_BOOL, ir_ins(F, OP_UGT, IT_I32, e->v, ir_const(F, IT_I32, 1)), 'L', 'u', ty_bool, 0, e->v, 0, tok.loc);
    e->ty = unqual(t);
    if (e->bitwidth) {
        int w = e->bitwidth;
        e->v = bit_extract(t, e->v, e->bitoff, e->bitwidth);
        e->bitwidth = 0;
        /* the integer promotions: a bit-field all of whose values an int can hold is an int in arithmetic, whatever
           it was declared as ("x.u3 - 2" is negative for unsigned u3 : 3, and so for unsigned long long ull3 : 3);
           wider ones keep their type */
        if (!opt_cxx && t->kind >= TY_INT && t->kind != TY_BOOL && type_is_int(t) && !type_is_128(t) &&
            (w < 32 || (w == 32 && !type_is_unsigned(t))) && e->ty != ty_int) {
            if (type_ir(e->ty) == IT_I64)
                e->v = ir_ins(F, OP_TRUNC, IT_I32, e->v, 0);
            e->ty = ty_int;
        }
    }
}

static Type *unqual(Type *t)
{
    if (!t->quals && !t->xalign)
        return t;
    switch (t->kind) {
    case TY_VOID: return ty_void;
    case TY_CHAR: return ty_char;
    case TY_SCHAR: return ty_schar;
    case TY_UCHAR: return ty_uchar;
    case TY_SHORT: return ty_short;
    case TY_USHORT: return ty_ushort;
    case TY_INT: return ty_int;
    case TY_UINT: return ty_uint;
    case TY_LONG: return ty_long;
    case TY_ULONG: return ty_ulong;
    case TY_LLONG: return ty_llong;
    case TY_ULLONG: return ty_ullong;
    case TY_BOOL: return ty_bool;
    case TY_INT128: return ty_int128;
    case TY_UINT128: return ty_uint128;
    case TY_FLOAT16: return ty_float16;
    case TY_BF16: return ty_bf16;
    case TY_FLOAT: return ty_float;
    case TY_DOUBLE: return ty_double;
    case TY_LDOUBLE: return ty_ldouble;
    case TY_PTR: return type_ptr(t->base);
    case TY_STRUCT:
    case TY_UNION: return t->canon;
    }
    return t;
}

/* Convert an rvalue to type "to". */
static void convert(Expr *e, Type *to)
{
    Type *from = e->ty;
    int fi, ti;
    to = unqual(to);
    if (special_convert(e, to))
        return;
    from = e->ty;
    if (to->kind == TY_VOID || type_is_record(to) || from->kind == TY_VOID) {
        e->ty = to;
        return;
    }
    if (type_is_128(from) && !type_is_128(to)) {
        if (to->kind == TY_BOOL)
            e->v = ir_ins(F, OP_OR, IT_I64, e->v, e->hi);
        else if (type_is_float(to))
            error_at(tok.loc, "128-bit integers cannot be converted to floating point");
        e->hi = 0;
        e->ty = from = ty_ulong; /* the lower half */
    } else if (type_is_128(to)) {
        if (!type_is_128(from)) {
            int sgn = !type_is_unsigned(from);
            if (!type_is_int(from) && from->kind != TY_PTR)
                error_at(tok.loc, "invalid conversion to a 128-bit integer");
            convert(e, sgn ? ty_long : ty_ulong);
            e->hi = sgn ? ir_ins(F, OP_SAR, IT_I64, e->v, ir_const(F, IT_I64, 63)) : ir_const(F, IT_I64, 0);
        }
        e->ty = to;
        return;
    }
    fi = type_ir(from);
    ti = type_ir(to);
    if (to->kind == TY_BOOL) {
        if (from->kind != TY_BOOL)
            e->v = type_is_float(from) ? ir_ins(F, OP_FNE, IT_I32, e->v, ir_fconst(F, fi, 0.0))
                                       : ir_ins(F, OP_NE, IT_I32, e->v, ir_const(F, fi, 0));
        e->ty = to;
        return;
    }
    if (type_is_float(to)) {
        if (type_is_float(from)) {
            if (fi != ti)
                e->v = ir_ins(F, ti == IT_F64 ? OP_FEXT : OP_FTRUNC, ti, e->v, 0);
        } else {
            e->v = ir_ins(F, type_is_unsigned(from) ? OP_UITOF : OP_SITOF, ti, e->v, 0);
        }
        e->ty = to;
        return;
    }
    if (type_is_float(from)) {
        if (opt_san & SAN_FCAST)
            ub_fcast(e->v, from, to, tok.loc);
        e->v = ir_ins(F, type_is_unsigned(to) ? OP_FTOUI : OP_FTOSI, ti, e->v, 0);
    } else if (fi == IT_I32 && ti == IT_I64) {
        if (from->kind == TY_INT && !type_is_unsigned(from) && opt_arch == ARCH_X64 && !cur_fn_dev && !opt_dev_parse && !opt_cuda &&
            !opt_wrapv)
            e->v = widen_sum(e->v, 3);
        else
            e->v = ir_ins(F, type_is_unsigned(from) ? OP_ZEXT32 : OP_SEXT32, IT_I64, e->v, 0);
    } else if (fi == IT_I64 && ti == IT_I32) {
        e->v = ir_ins(F, OP_TRUNC, IT_I32, e->v, 0);
    }
    if (from->kind != to->kind) {
        switch (to->kind) {
        case TY_CHAR:
        case TY_SCHAR:
            e->v = ir_ins(F, to->kind == TY_CHAR && type_is_unsigned(to) ? OP_ZEXT8 : OP_SEXT8, IT_I32, e->v, 0);
            break;
        case TY_UCHAR:
            e->v = ir_ins(F, OP_ZEXT8, IT_I32, e->v, 0);
            break;
        case TY_SHORT:
            if (from->kind != TY_CHAR && from->kind != TY_SCHAR && from->kind != TY_UCHAR)
                e->v = ir_ins(F, OP_SEXT16, IT_I32, e->v, 0);
            break;
        case TY_USHORT:
            if (from->kind != TY_UCHAR)
                e->v = ir_ins(F, OP_ZEXT16, IT_I32, e->v, 0);
            break;
        }
    }
    e->ty = to;
}

static u32 to_bool(Expr *e)
{
    int it = type_ir(e->ty);
    if (!type_is_scalar(e->ty))
        error_at(tok.loc, "scalar value required");
    if (type_is_128(e->ty))
        {
            u32 sq19_ = ir_const(F, IT_I64, 0);
            u32 sq20_ = ir_ins(F, OP_OR, IT_I64, e->v, e->hi);
            return ir_ins(F, OP_NE, IT_I32, sq20_, sq19_);
        }
    if (it == IT_F32 || it == IT_F64)
        return ir_ins(F, OP_FNE, IT_I32, e->v, ir_fconst(F, it, 0.0));
    if (F == const_func && F->ins[e->v].op == OP_ADDR)
        return ir_const(F, IT_I32, 1);
    return ir_ins(F, OP_NE, IT_I32, e->v, ir_const(F, it, 0));
}

/* (0 as a pointer to a qualified void is no null pointer constant: with it ?: gives a pointer to void) */
#define NULL_QUAL(x) (!opt_cxx && (x).ty->kind == TY_PTR && ((x).ty->base->quals & (Q_CONST | Q_VOLATILE)))

static int is_null_const(Expr *e)
{
    u64 c;
    return e->konst && ir_is_const(F, e->v, &c) && c == 0 &&
           (type_is_int(e->ty) || (e->ty->kind == TY_PTR && e->ty->base->kind == TY_VOID));
}

/* A block copy or clear of size bytes; align: what both addresses are known to be multiples of (mem, for
   the targets that may not use wider loads and stores than that). */
static u32 emit_mem(int op, u32 dst, u32 src, u64 size, u32 align)
{
    u32 m = ir_raw(F, op, IT_VOID, dst, src);
    F->ins[m].c = (u32)size;
    F->ins[m].mem = (u8)(align > 16 ? 16 : align);
    if (F->cur)
        ir_append(F, F->cur, m);
    return m;
}

static void store(Expr *lv, u32 val)
{
    Type *t = lv->ty;
    int vm = vec_mem(t);
    if (vm) {
        /* (x86-64: a vector that is one register is copied as one) */
        ir_store(F, vm, lv->v, ir_load(F, vec_ity(vm), vm, val));
        return;
    }
    if (type_is_record(t)) {
        emit_mem(OP_MEMCPY, lv->v, val, type_size(t), type_align(t));
        return;
    }
    if ((t->quals & (Q_ATOMIC | Q_VOLATILE)) && !lv->bitwidth && atomic_able(t) && ((t->quals & Q_ATOMIC) || !opt_cxx)) {
        u32 args[2];
        args[0] = lv->v;
        args[1] = atomic_raw(t, val);
        atomic_call(ATOM_STORE, t, args, 2, !(t->quals & Q_ATOMIC));
        return;
    }
    if (lv->bitwidth) {
        int it = type_ir(t);
        u64 mask = (lv->bitwidth >= 64 ? ~(u64)0 : (((u64)1 << lv->bitwidth) - 1)) << lv->bitoff;
        u32 unit = ir_load(F, it, type_mem(t), lv->v);
        u32 sh = ir_ins(F, OP_SHL, it, val, ir_const(F, it, lv->bitoff));
        sh = ir_ins(F, OP_AND, it, sh, ir_const(F, it, mask));
        unit = ir_ins(F, OP_AND, it, unit, ir_const(F, it, ~mask));
        val = ir_ins(F, OP_OR, it, unit, sh);
    }
    store_val(t, lv->v, val);
}

static void store_expr(Expr *lv, Expr *val)
{
    store(lv, val->v);
    if (type_is_128(lv->ty))
        ir_store(F, M_64, ir_ins(F, OP_ADD, IT_I64, lv->v, ir_const(F, IT_I64, 8)), val->hi);
}

static void need_lvalue(Expr *e)
{
    if (!e->lval)
        error_at(tok.loc, "lvalue required");
    if (e->ty->kind == TY_ARRAY || e->ty->kind == TY_FUNC || !type_complete(e->ty))
        error_at(tok.loc, "cannot assign to this type");
}

/* What the program assigns to, increments or decrements must not be const: the object itself, or the structure
   or array it is a member or element of. (C++ is left as it was: a mutable member of a const object may be
   assigned, and mutable is read and forgotten here.) */
static void need_modifiable(const Expr *e, u32 loc, const char *what)
{
    Type *t = e->ty;
    if (opt_cxx)
        return;
    while (t && t->kind == TY_ARRAY && !(t->quals & Q_CONST))
        t = t->base;
    if (t && (t->quals & Q_CONST))
        error_at(loc, "%s a const object", what);
}

/* C: a pointer to const does not become a pointer to non-const without a cast: in an assignment, an initializer,
   an argument or a returned value that would let the program write what it said it would not (and what may lie
   in read-only memory). what: "assignment", "initializer", "argument", "return". */
static void qual_keep(const Expr *e, Type *to, u32 loc, const char *what)
{
    Type *fb, *tb;
    unsigned fq = 0, tq = 0;
    if (opt_cxx || !to || to->kind != TY_PTR || !e->ty || (e->ty->kind != TY_PTR && e->ty->kind != TY_ARRAY))
        return;
    fb = e->ty->base;
    tb = to->base;
    /* a qualifier of an array type is its element's (C23 6.7.4): the member m[3][4] of a const struct is const double [3][4]
       whichever level the type carries it on, and decays to const double (*)[4] (unwrap's `const double (*m)[4] = a->m;`) */
    while (fb && fb->kind == TY_ARRAY) {
        fq |= fb->quals;
        fb = fb->base;
    }
    while (tb && tb->kind == TY_ARRAY) {
        tq |= tb->quals;
        tb = tb->base;
    }
    if (fb && tb && ((fq | fb->quals) & Q_CONST) && !((tq | tb->quals) & Q_CONST)) {
        if (!(opt_permissive & PERM_DISCARD_QUAL))
            error_at(loc, "%s discards 'const' from what the pointer points to (a cast says that it is meant)", what);
        if (!(opt_permissive & PERM_DISCARD_QUIET))
            warn_at(loc, "%s discards 'const' from what the pointer points to", what);
    }
}

/* C (6.5.16.1, which initializers, arguments and returns follow): an integer does not become a pointer, nor a pointer an
   integer, without a cast. A null pointer constant is the exception, and a pointer may become a bool (a comparison with
   null). gcc 14 and clang make both errors (int-conversion); before this mcc said nothing, and `int x = ptr;` hid a
   bug in recon's h5.c. what: as qual_keep's. (C++ has its own rules: not here.) */
static void int_ptr(Expr *e, Type *to, u32 loc, const char *what)
{
    const char *m = 0;
    if (opt_cxx || !to || !e->ty)
        return;
    if ((to->kind == TY_PTR && type_is_float(e->ty)) ||
        ((e->ty->kind == TY_PTR || e->ty->kind == TY_ARRAY || e->ty->kind == TY_FUNC) && type_is_float(to)))
        error_at(loc, "incompatible types in %s: a pointer and a floating type", what);
    if (to->kind == TY_PTR && type_is_int(e->ty) && !is_null_const(e))
        m = "makes a pointer from an integer without a cast";
    else if ((e->ty->kind == TY_PTR || e->ty->kind == TY_ARRAY || e->ty->kind == TY_FUNC) && type_is_int(to) && to->kind != TY_BOOL)
        m = "makes an integer from a pointer without a cast";
    if (!m)
        return;
    if (!(opt_permissive & PERM_INT_CONV))
        error_at(loc, "%s %s", what, m);
    if (!(opt_permissive & PERM_INT_CONV_QUIET))
        warn_at(loc, "%s %s", what, m);
}

/* C (6.5.16.1): a pointer becomes a pointer to another type only through void * or a cast; an int * given for a
   const int64_t * parameter is a constraint violation that needs a diagnostic (nwc's mx wgrad passed an int[11] where an
   int64_t * was taken: mcc said nothing and the gradient was wrong for hours). gcc 14 makes it an error; here it is a
   warning, and an error under -Werror=incompatible-pointer-types (nwc's flags). Lenient where gcc's -Wpointer-sign is:
   integers of one size (signedness, long against long long, char) pass, and function pointers are not looked at. */
static int ptr_target_ok(Type *a, Type *b)
{
    if (!a || !b || a == b || a->kind == TY_VOID || b->kind == TY_VOID)
        return 1;
    if (type_is_int(a) && type_is_int(b))
        return type_size(a) == type_size(b);
    if (a->kind != b->kind)
        return 0;
    switch (a->kind) {
    case TY_PTR:
    case TY_ARRAY:
        return ptr_target_ok(a->base, b->base);
    case TY_STRUCT:
    case TY_UNION:
        return (a->canon ? a->canon : a) == (b->canon ? b->canon : b);
    }
    return 1;
}

/* C (6.5.6, 6.5.8, 6.5.9, 6.5.15): two pointers subtracted, compared or chosen between by ?: point to compatible types
   (or one to void, for ==, != and ?:): what: "subtraction", "comparison", "conditional expression" */
static void ptr_pair(Type *a, Type *b, int void_ok, u32 loc, const char *what)
{
    if (opt_cxx || !a || !b || a->kind != TY_PTR || b->kind != TY_PTR || (opt_permissive & PERM_PTR_CONV_QUIET))
        return;
    if (void_ok && (a->base->kind == TY_VOID || b->base->kind == TY_VOID))
        return;
    if (ptr_target_ok(a->base, b->base) && ptr_target_ok(b->base, a->base))
        return;
    if (opt_werror_ptr)
        error_at(loc, "%s of pointers to different types", what);
    warn_at(loc, "%s of pointers to different types", what);
}

/* whether the code being read can run: warnings are not for what a constant condition left out (an unrolled loop's
   "if (i < 4) a[i] = x" when i is 4, the float branch of glibc's isnan on a double) */
static int live(void)
{
    return F->cur && F != const_func && (F->cur == 1 || F->blk[F->cur].npreds);
}

/* an upper bound of a 64-bit value (unsigned), from what it is made of: x >> 16 & 1 is at most 1 */
static u64 bound64(u32 v, int depth)
{
    Ins *i = &F->ins[v];
    u64 c, a, b;
    if (ir_is_const(F, v, &c))
        return c;
    if (depth <= 0)
        return ~(u64)0;
    if (i->ty == IT_I32 || i->op == OP_ZEXT32)
        return i->op == OP_ZEXT32 ? ir_umax(F, i->a) : ir_umax(F, v);
    if (i->op == OP_AND) {
        a = bound64(i->a, depth - 1);
        b = bound64(i->b, depth - 1);
        return a < b ? a : b;
    }
    if (i->op == OP_SHR && ir_is_const(F, i->b, &c) && c < 64)
        return bound64(i->a, depth - 1) >> c;
    if (i->op == OP_UREM && ir_is_const(F, i->b, &c) && c)
        return c - 1;
    return ~(u64)0;
}

/* whether e (an integer) is never negative: a constant that is not, or a 32-bit value bounded below 2^31 */
static int nonneg(const Expr *e)
{
    u64 c;
    if (type_is_unsigned(e->ty) && type_size(e->ty) < 4)
        return 1;
    if (!e->v)
        return 0;
    if (ir_is_const(F, e->v, &c))
        return type_size(e->ty) >= 8 ? (i64)c >= 0 : (c & 0x80000000u) == 0;
    return F->ins[e->v].ty == IT_I32 && ir_umax(F, e->v) < 0x80000000u;
}

/* -Wshorten-64-to-32, -Wfloat-conversion: an implicit conversion of e to the type to that may change its value */
static void narrow_conv(const Expr *e, Type *to, u32 loc, const char *what)
{
    u64 c;
    double d;
    if (!e->ty || !to || !live())
        return;
    to = unqual(to);
    if (type_is_int(e->ty) && type_is_int(to) && to->kind != TY_BOOL && type_size(e->ty) == 8 && type_size(to) <= 4 &&
        !type_is_128(e->ty) && warn_on(W_SHORTEN)) {
        if (e->v && ir_is_const(F, e->v, &c)) {
            i64 s = (i64)c;
            u32 bits = 8 * type_size(to);
            if ((s >= -((i64)1 << (bits - 1)) && s < ((i64)1 << (bits - 1))) || c < ((u64)1 << bits))
                return;
        }
        if (e->v && bound64(e->v, 6) < ((u64)1 << (8 * type_size(to) - 1)))
            return;
        warnw(W_SHORTEN, loc, "%s: an implicit conversion of a 64-bit integer to a %u-bit one, which may lose its value", what,
              8 * type_size(to));
    }
    if (type_is_float(e->ty) && to->kind == TY_FLOAT && (e->ty->kind == TY_DOUBLE || e->ty->kind == TY_LDOUBLE) &&
        warn_on(W_FLOAT_CONV)) {
        if (e->v && ir_is_fconst(F, e->v, &d) && (double)(float)d == d)
            return;
        warnw(W_FLOAT_CONV, loc, "%s: an implicit conversion of a double to float, which may lose precision", what);
    }
}

static void ptr_conv(const Expr *e, Type *to, u32 loc, const char *what)
{
    Type *fb;
    if (opt_cxx || !to || to->kind != TY_PTR || !e->ty || is_null_const((Expr *)e) || (opt_permissive & PERM_PTR_CONV_QUIET))
        return;
    if (e->ty->kind == TY_PTR || e->ty->kind == TY_ARRAY)
        fb = e->ty->base;
    else if (e->ty->kind == TY_FUNC)
        fb = e->ty;
    else
        return;
    if (ptr_target_ok(fb, to->base))
        return;
    if (opt_werror_ptr)
        error_at(loc, "%s: incompatible pointer types (the pointers point to different types)", what);
    warn_at(loc, "%s: incompatible pointer types (the pointers point to different types)", what);
}

/* ---- -fsanitize=undefined ----
   Each check is a branch on the fault to a block of its own that reports it and comes back (or traps, or does not
   come back: -fsanitize-trap=, -fno-sanitize-recover=). The report is a call of libc/src/ubsan.c's
   __mcc_ubsan (site, a, b), site a constant string made here: the kind of fault, how to print the values, the type,
   a number (an alignment), and FILE:LINE:COLUMN; a and b are the values involved. Host code only. */
static u32 string_sym(const u8 *data, size_t len);
static int ub_amp;     /* the operand of unary & is being read: there a[n] (one past the end) and *p are no access */
static u32 ub_flex_v;  /* the address member () made last for the last member of a record: an array there may be flexible */

static int ub_on(int bit)
{
    return (opt_san & bit) && F && F->cur && F != const_func && !cx_fn_parse && !cur_fn_dev && !opt_dev_parse;
}

static void ub_tyname(Buf *b, Type *t, int depth)
{
    static const char *const names[] = {"void", "_Bool", "char", "signed char", "unsigned char", "short",
                                        "unsigned short", "int", "unsigned int", "long", "unsigned long", "long long",
                                        "unsigned long long", "__int128", "unsigned __int128", "__bf16", "_Float16",
                                        "float", "double", "long double"};
    char num[32];
    if (depth > 6) {
        buf_put(b, "...", 3);
    } else if (t->kind <= TY_LDOUBLE) {
        if (t->quals & Q_CONST)
            buf_put(b, "const ", 6);
        buf_put(b, names[t->kind], strlen(names[t->kind]));
    } else if (t->kind == TY_PTR) {
        ub_tyname(b, t->base, depth + 1);
        buf_put(b, " *", 2);
    } else if (t->kind == TY_ARRAY) {
        ub_tyname(b, t->base, depth + 1);
        sprintf(num, "[%lu]", (unsigned long)t->len);
        buf_put(b, num, strlen(num));
    } else if (t->kind == TY_STRUCT || t->kind == TY_UNION) {
        u32 tag = t->tag ? t->tag : t->canon ? t->canon->tag : 0;
        buf_put(b, t->kind == TY_STRUCT ? "struct " : "union ", t->kind == TY_STRUCT ? 7 : 6);
        if (tag)
            buf_put(b, intern_str(tag), strlen(intern_str(tag)));
        else
            buf_put(b, "(unnamed)", 9);
    } else if (t->kind == TY_FUNC) {
        buf_put(b, "function", 8);
    } else {
        buf_put(b, "?", 1);
    }
}

/* how the run time prints a value of type t: i u (32 bits) l m (64), p pointer, f d floating, b _Bool */
static int ub_tcode(Type *t)
{
    if (!t)
        return 'l';
    if (t->kind == TY_FLOAT)
        return 'f';
    if (type_is_float(t))
        return 'd';
    if (t->kind == TY_PTR)
        return 'p';
    if (t->kind == TY_BOOL)
        return 'b';
    if (!type_is_int(t))
        return 'l';
    if (type_ir(t) == IT_I64)
        return type_is_unsigned(t) ? 'm' : 'l';
    return type_is_unsigned(t) ? 'u' : 'i';
}

static u32 ub_site(int kind, int tcode, Type *t, u64 extra, u32 loc)
{
    Buf m;
    char num[48];
    const char *file = "?";
    u32 line = 0, col = 0, s;
    memset(&m, 0, sizeof m);
    buf_u8(&m, (u32)kind);
    buf_u8(&m, (u32)tcode);
    if (t)
        ub_tyname(&m, t, 0);
    buf_u8(&m, 0);
    sprintf(num, "%lu", (unsigned long)extra);
    buf_put(&m, num, strlen(num) + 1);
    loc_line(loc, &file, &line, &col); /* (loc_decode counts the lines anew each time: slow, with a check at every + and *) */
    buf_put(&m, file, strlen(file));
    sprintf(num, ":%lu:%lu", (unsigned long)line, (unsigned long)col);
    buf_put(&m, num, strlen(num) + 1);
    s = string_sym(m.p, m.len);
    free(m.p);
    return ir_addr(F, s, 0);
}

static u32 ub_fn(const char *name, int fp, int trap)
{
    u32 id = intern_cstr(name);
    Sym *s;
    names_reserve(id);
    s = gsyms[id];
    if (!s) {
        Type **ps = (Type **)arena_alloc(&A, 3 * sizeof(Type *));
        ps[0] = type_ptr(ty_char);
        ps[1] = fp ? ty_double : ty_long;
        ps[2] = ty_long;
        s = new_sym(id, SK_VAR, type_func(ty_void, ps, 0, fp ? 2 : 3, 0, 0));
        gsyms[id] = s;
    }
    if (trap)
        O->syms[sym_obj(s)].trap = 1; /* the call is a ud2 (x64.c, arm64.c) */
    return ir_addr(F, sym_obj(s), 0);
}

/* v (of type t) as the 64-bit argument of a report */
static u32 ub_arg(u32 v, Type *t, int fp)
{
    if (fp) {
        if (!v)
            return ir_fconst(F, IT_F64, 0.0);
        return F->ins[v].ty == IT_F32 ? ir_ins(F, OP_FEXT, IT_F64, v, 0) : v;
    }
    if (!v)
        return ir_const(F, IT_I64, 0);
    if (F->ins[v].ty == IT_I32)
        return ir_ins(F, t && type_is_unsigned(t) ? OP_ZEXT32 : OP_SEXT32, IT_I64, v, 0);
    return v;
}

/* the check: where bad is not 0, the fault kind of type t (named in the report) with the values a and b; tcode: how
   a and b are printed (0: as t) */
static void ub_check(int bit, u32 bad, int kind, int tcode, Type *t, u64 extra, u32 a, u32 b, u32 loc)
{
    u32 fail, cont, args[3];
    u64 c;
    int fp;
    if (!F->cur || (ir_is_const(F, bad, &c) && !c))
        return;
    if (!tcode)
        tcode = ub_tcode(t);
    fp = tcode == 'f' || tcode == 'd';
    fail = ir_new_block(F);
    cont = ir_new_block(F);
    ir_br(F, bad, fail, cont);
    F->cur = fail;
    if (opt_san_trap & bit) {
        ir_call(F, IT_VOID, ub_fn("__mcc_ubsan_trap", 0, 1), args, 0, 0xffffffffU, 0);
    } else {
        int abort_ = (opt_san_norecover & bit) != 0;
        args[0] = ub_site(kind, tcode, t, extra, loc);
        args[1] = ub_arg(a, t, fp);
        args[2] = ub_arg(b, t, 0);
        ir_call(F, IT_VOID, ub_fn(fp ? (abort_ ? "__mcc_ubsan_fabort" : "__mcc_ubsan_f")
                                     : (abort_ ? "__mcc_ubsan_abort" : "__mcc_ubsan"), fp, 0),
                args, fp ? 2 : 3, 0xffffffffU, 0);
    }
    ir_jmp(F, cont);
    F->cur = cont;
}

#define UB_I(op, ty, a, b) ir_ins(F, op, ty, a, b)

/* a signed sum, difference or product r = a op b (irop) of type t: did it wrap? */
static void ub_arith(int irop, Type *t, u32 a, u32 b, u32 r, u32 loc)
{
    int it = type_ir(t);
    u32 bad, zero = ir_const(F, it, 0);
    if (!ub_on(SAN_SIGNED) || !type_is_int(t) || type_is_unsigned(t) || t->kind < TY_INT || type_is_128(t))
        return;
    if (irop == OP_ADD)
        bad = UB_I(OP_SLT, IT_I32, UB_I(OP_AND, it, UB_I(OP_XOR, it, a, r), UB_I(OP_XOR, it, b, r)), zero);
    else if (irop == OP_SUB)
        bad = UB_I(OP_SLT, IT_I32, UB_I(OP_AND, it, UB_I(OP_XOR, it, a, b), UB_I(OP_XOR, it, a, r)), zero);
    else if (irop == OP_MUL && it == IT_I32) {
        u32 p = UB_I(OP_MUL, IT_I64, UB_I(OP_SEXT32, IT_I64, a, 0), UB_I(OP_SEXT32, IT_I64, b, 0));
        bad = UB_I(OP_NE, IT_I32, UB_I(OP_SEXT32, IT_I64, UB_I(OP_TRUNC, IT_I32, p, 0), 0), p);
    } else if (irop == OP_MUL) {
        u32 hi = UB_I(OP_SMULH, IT_I64, a, b);
        bad = UB_I(OP_NE, IT_I32, hi, UB_I(OP_SAR, IT_I64, UB_I(OP_MUL, IT_I64, a, b), ir_const(F, IT_I64, 63)));
    } else
        return;
    ub_check(SAN_SIGNED, bad, irop == OP_ADD ? '+' : irop == OP_SUB ? '-' : '*', 0, t, 0, a, b, loc);
}

/* before a / b or a % b of type t: the divisor to divide by (where a report goes on, a faulty one is replaced by 1, so
   that the program does not die of the division it was told of) */
static u32 ub_select(int it, u32 c, u32 a, u32 b)
{
    u32 v = ir_raw(F, OP_SELECT, it, c, a);
    F->ins[v].c = b;
    ir_append(F, F->cur, v);
    return v;
}

static u32 ub_div(Type *t, u32 a, u32 b, u32 loc)
{
    int it;
    u32 bad;
    if (!type_is_int(t) || type_is_128(t))
        return b;
    it = type_ir(t);
    if (ub_on(SAN_DIVZERO)) {
        bad = UB_I(OP_EQ, IT_I32, b, ir_const(F, it, 0));
        ub_check(SAN_DIVZERO, bad, 'z', 0, t, 0, a, b, loc);
        if (!(opt_san_trap & SAN_DIVZERO) && !(opt_san_norecover & SAN_DIVZERO) && F->cur)
            b = ub_select(it, bad, ir_const(F, it, 1), b);
    }
    if (ub_on(SAN_SIGNED) && !type_is_unsigned(t) && t->kind >= TY_INT) {
        bad = UB_I(OP_AND, IT_I32,
                   UB_I(OP_EQ, IT_I32, a, ir_const(F, it, it == IT_I64 ? 0x8000000000000000UL : 0xffffffff80000000UL)),
                   UB_I(OP_EQ, IT_I32, b, ir_const(F, it, ~(u64)0)));
        ub_check(SAN_SIGNED, bad, '/', 0, t, 0, a, b, loc);
        if (!(opt_san_trap & SAN_SIGNED) && !(opt_san_norecover & SAN_SIGNED) && F->cur)
            b = ub_select(it, bad, ir_const(F, it, 1), b);
    }
    return b;
}

/* a << b, a >> b of the (promoted) type t, b already of the same width */
static void ub_shift(int shl, Type *t, u32 a, u32 b, u32 loc)
{
    int it = type_ir(t), w = it == IT_I64 ? 64 : 32;
    if (!type_is_int(t) || type_is_128(t))
        return;
    if (ub_on(SAN_SHIFT_EXP))
        ub_check(SAN_SHIFT_EXP, UB_I(OP_UGE, IT_I32, b, ir_const(F, it, (u64)w)), '<', 0, t, 0, a, b, loc);
    if (shl && ub_on(SAN_SHIFT_BASE) && !type_is_unsigned(t)) {
        /* the bits from w - 1 - b up (the sign and what is shifted into it) must all be 0 */
        u32 k = UB_I(OP_AND, it, UB_I(OP_SUB, it, ir_const(F, it, (u64)(w - 1)), b), ir_const(F, it, (u64)(w - 1)));
        u32 bad = UB_I(OP_AND, IT_I32, UB_I(OP_ULT, IT_I32, b, ir_const(F, it, (u64)w)),
                       UB_I(OP_NE, IT_I32, UB_I(OP_SHR, it, a, k), ir_const(F, it, 0)));
        ub_check(SAN_SHIFT_BASE, bad, 'b', 0, t, 0, a, b, loc);
    }
}

static void ub_neg(Type *t, u32 a, u32 loc)
{
    int it = type_ir(t);
    if (!ub_on(SAN_SIGNED) || !type_is_int(t) || type_is_unsigned(t) || t->kind < TY_INT || type_is_128(t))
        return;
    ub_check(SAN_SIGNED, UB_I(OP_EQ, IT_I32, a, ir_const(F, it, it == IT_I64 ? 0x8000000000000000UL : 0xffffffff80000000UL)),
             'n', 0, t, 0, a, 0, loc);
}

/* the two checks as one branch where they end alike (fewer blocks: the register allocator's time grows with them) */
static int ub_alike(int b1, int b2)
{
    return !(opt_san_trap & b1) == !(opt_san_trap & b2) && !(opt_san_norecover & b1) == !(opt_san_norecover & b2);
}

/* p is about to be used to reach an object of type t (kind 'N': *p or p[i], 'M': p->m). Null and misaligned are one
   check where they can be: the run time tells them apart by p */
static void ub_deref(u32 p, Type *t, int kind, u32 loc)
{
    u32 al = 0, isnull = 0, mis = 0;
    if (t->kind == TY_FUNC || t->kind == TY_VOID)
        return;
    if (ub_on(SAN_NULL))
        isnull = UB_I(OP_EQ, IT_I32, p, ir_const(F, IT_I64, 0));
    if (ub_on(SAN_ALIGN) && type_complete(t) && (al = (u32)type_align(t)) > 1)
        mis = UB_I(OP_NE, IT_I32, UB_I(OP_AND, IT_I64, p, ir_const(F, IT_I64, al - 1)), ir_const(F, IT_I64, 0));
    if (isnull && mis && ub_alike(SAN_NULL, SAN_ALIGN)) {
        ub_check(SAN_NULL, UB_I(OP_OR, IT_I32, isnull, mis), kind, 'p', t, al, p, 0, loc);
        return;
    }
    if (isnull)
        ub_check(SAN_NULL, isnull, kind, 'p', t, al, p, 0, loc);
    if (mis)
        ub_check(SAN_ALIGN, mis, kind, 'p', t, al, p, 0, loc);
}

/* r = p + off (bytes, signed): did it wrap, or move a null pointer? (one check: the run time sees which by p) */
static void ub_ptradd(u32 p, u32 off, u32 r, u32 loc)
{
    u32 bad;
    if (!ub_on(SAN_PTROVF))
        return;
    bad = UB_I(OP_AND, IT_I32, UB_I(OP_NE, IT_I32, r, p),
               UB_I(OP_OR, IT_I32, UB_I(OP_EQ, IT_I32, p, ir_const(F, IT_I64, 0)),
                    UB_I(OP_XOR, IT_I32, UB_I(OP_ULT, IT_I32, r, p), UB_I(OP_SLT, IT_I32, off, ir_const(F, IT_I64, 0)))));
    ub_check(SAN_PTROVF, bad, 'P', 'p', 0, 0, p, r, loc);
}

/* a floating value v of type from converted to the integer type to: is it in range? */
static void ub_fcast(u32 v, Type *from, Type *to, u32 loc)
{
    u32 x, ok;
    int bits;
    double lo, hi;
    if (!ub_on(SAN_FCAST) || to->kind == TY_BOOL || !type_is_int(to) || type_is_128(to))
        return;
    bits = (int)type_size(to) * 8;
    x = F->ins[v].ty == IT_F32 ? ir_ins(F, OP_FEXT, IT_F64, v, 0) : v;
    if (type_is_unsigned(to)) {
        lo = -1.0;
        hi = bits == 64 ? 18446744073709551616.0 : (double)(1UL << bits);
        ok = UB_I(OP_FGT, IT_I32, x, ir_fconst(F, IT_F64, lo));
    } else {
        lo = bits == 64 ? -9223372036854775808.0 : -(double)(1UL << (bits - 1));
        hi = bits == 64 ? 9223372036854775808.0 : (double)(1UL << (bits - 1));
        ok = bits == 64 ? UB_I(OP_FGE, IT_I32, x, ir_fconst(F, IT_F64, lo))
                        : UB_I(OP_FGT, IT_I32, x, ir_fconst(F, IT_F64, lo - 1.0));
    }
    ok = UB_I(OP_AND, IT_I32, ok, UB_I(OP_FLT, IT_I32, x, ir_fconst(F, IT_F64, hi)));
    ub_check(SAN_FCAST, UB_I(OP_EQ, IT_I32, ok, ir_const(F, IT_I32, 0)), 'F', from->kind == TY_FLOAT ? 'f' : 'd', to, 0, x, 0,
             loc);
}

/* the token after an operand: is it a postfix operator that goes on with it? */
static int ub_postfix_end(void)
{
    switch (tok.kind) {
    case T_LBRACK: case T_DOT: case T_ARROW: case T_LPAREN: case T_INC: case T_DEC:
        return 0;
    }
    return 1;
}

/* e[idx], e the pointer (rvalue) an array aty (or a pointer) gave; flex: the array is the last member of a record
   (with -fstrict-flex-arrays=0, gcc's and clang's default, any such array may be a flexible one); amp: the operand of
   unary & (&a[n] is the end of a: no fault) */
static void ub_subscript(Expr *e, Type *aty, Expr *idx, int flex, int amp, u32 loc)
{
    int end = amp && ub_postfix_end();
    if (e->ty->kind != TY_PTR || !type_is_int(idx->ty) || type_is_128(idx->ty))
        return;
    if (aty->kind == TY_ARRAY) {
        Expr ix = *idx;
        int uns = type_is_unsigned(idx->ty);
        if (!ub_on(SAN_BOUNDS) || flex || !aty->len || aty->vslot)
            return;
        convert(&ix, uns ? ty_ulong : ty_long);
        ub_check(SAN_BOUNDS, ir_ins(F, end ? OP_UGT : OP_UGE, IT_I32, ix.v, ir_const(F, IT_I64, aty->len)), 'B',
                 uns ? 'm' : 'l', aty, 0, ix.v, 0, loc);
    } else if (aty->kind == TY_PTR && !end) {
        ub_deref(e->v, aty->base, 'N', loc);
    }
}

/* lhs = rhs; leaves the assigned value in *lhs as an rvalue. */
static void binop(int op, Expr *l, Expr *r, u32 loc);
static void cx_binop(int op, Expr *l, Expr *r, u32 loc);
static void vec_binop(int op, Expr *l, Expr *r, u32 loc);

static int in_addrof; /* reading the operand of unary &: a[n] of an array of n is its end, no element (-Warray-bounds) */
static u32 nd_call; /* the value of the last call of a [[nodiscard]] function (-Wunused-result): not if it was assigned */

static void assign(Expr *lhs, Expr *rhs)
{
    nd_call = 0;
    need_lvalue(lhs);
    qual_keep(rhs, lhs->ty, tok.loc, "assignment");
    int_ptr(rhs, lhs->ty, tok.loc, "assignment");
    ptr_conv(rhs, lhs->ty, tok.loc, "assignment");
    narrow_conv(rhs, lhs->ty, tok.loc, "assignment");
    if (special_pair(lhs->ty, rhs->ty))
        convert(rhs, lhs->ty);
    if (type_is_record(lhs->ty)) {
        if (!type_is_record(rhs->ty) || lhs->ty->canon != rhs->ty->canon)
            error_at(tok.loc, "incompatible types in assignment");
    } else if (!type_is_scalar(rhs->ty) || (type_is_record(rhs->ty))) {
        error_at(tok.loc, "incompatible types in assignment");
    } else if ((lhs->ty->kind == TY_PTR) != (rhs->ty->kind == TY_PTR) &&
               (type_is_float(lhs->ty) || type_is_float(rhs->ty))) {
        error_at(tok.loc, "incompatible types in assignment");
    }
    convert(rhs, lhs->ty);
    store_expr(lhs, rhs);
    if (lhs->bitwidth)
        rhs->v = bit_extract(lhs->ty, ir_ins(F, OP_SHL, type_ir(lhs->ty), rhs->v,
                                             ir_const(F, type_ir(lhs->ty), lhs->bitoff)),
                             lhs->bitoff, lhs->bitwidth);
    *lhs = *rhs;
    lhs->lval = 0;
    lhs->bitwidth = 0;
    lhs->konst = 0;
}

static u32 select64(u32 c, u32 a, u32 b)
{
    u32 v = ir_raw(F, OP_SELECT, IT_I64, c, a);
    F->ins[v].c = b;
    if (F->cur)
        ir_append(F, F->cur, v);
    return v;
}

#define I64OP(op, a, b) ir_ins(F, op, IT_I64, a, b)
#define K64(x) ir_const(F, IT_I64, (u64)(x))

/* Arithmetic on 128-bit integers, done on the two halves. */
static void binop128(int op, Expr *l, Expr *r, u32 loc)
{
    u32 a = 0, ah = 0, b, bh, lo = 0, hi = 0, c;
    int uns;
    if (op == T_SHL || op == T_SHR) {
        u32 n, big, fill, inv;
        if (!type_is_128(l->ty)) {
            binop(op, l, r, loc);
            return;
        }
        uns = type_is_unsigned(l->ty);
        convert(r, ty_long);
        n = r->v;
        a = l->v;
        ah = l->hi;
        {
            u32 sq21_ = K64(0);
            u32 sq22_ = I64OP(OP_AND, n, K64(64));
            big = ir_ins(F, OP_NE, IT_I32, sq22_, sq21_);
        }
        inv = I64OP(OP_SUB, K64(63), n); /* taken modulo 64 by the shift */
        if (op == T_SHR) {
            fill = uns ? K64(0) : I64OP(OP_SAR, ah, K64(63));
            hi = I64OP(uns ? OP_SHR : OP_SAR, ah, n);
            {
                u32 sq23_ = I64OP(OP_SHL, I64OP(OP_SHL, ah, K64(1)), inv);
                u32 sq24_ = I64OP(OP_SHR, a, n);
                lo = I64OP(OP_OR, sq24_, sq23_);
            }
            l->v = select64(big, hi, lo);
            l->hi = select64(big, fill, hi);
        } else {
            lo = I64OP(OP_SHL, a, n);
            {
                u32 sq25_ = I64OP(OP_SHR, I64OP(OP_SHR, a, K64(1)), inv);
                u32 sq26_ = I64OP(OP_SHL, ah, n);
                hi = I64OP(OP_OR, sq26_, sq25_);
            }
            l->hi = select64(big, lo, hi);
            l->v = select64(big, K64(0), lo);
        }
        return;
    }
    {
        Type *t = type_usual(l->ty, r->ty);
        if (!type_is_int(l->ty) || !type_is_int(r->ty))
            error_at(loc, "invalid operands to a 128-bit operation");
        convert(l, t);
        convert(r, t);
        uns = type_is_unsigned(t);
    }
    a = l->v;
    ah = l->hi;
    b = r->v;
    bh = r->hi;
    switch (op) {
    case T_PLUS:
        lo = I64OP(OP_ADD, a, b);
        c = ir_ins(F, OP_ZEXT32, IT_I64, ir_ins(F, OP_ULT, IT_I32, lo, a), 0);
        hi = I64OP(OP_ADD, I64OP(OP_ADD, ah, bh), c);
        break;
    case T_MINUS:
        lo = I64OP(OP_SUB, a, b);
        c = ir_ins(F, OP_ZEXT32, IT_I64, ir_ins(F, OP_ULT, IT_I32, a, b), 0);
        hi = I64OP(OP_SUB, I64OP(OP_SUB, ah, bh), c);
        break;
    case T_STAR:
        lo = I64OP(OP_MUL, a, b);
        {
            u32 sq27_ = I64OP(OP_MUL, ah, b);
            u32 sq28_ = I64OP(OP_MUL, a, bh);
            u32 sq29_ = I64OP(OP_ADD, sq28_, sq27_);
            u32 sq30_ = I64OP(OP_UMULH, a, b);
            hi = I64OP(OP_ADD, sq30_, sq29_);
        }
        break;
    case T_AMP: lo = I64OP(OP_AND, a, b); hi = I64OP(OP_AND, ah, bh); break;
    case T_PIPE: lo = I64OP(OP_OR, a, b); hi = I64OP(OP_OR, ah, bh); break;
    case T_CARET: lo = I64OP(OP_XOR, a, b); hi = I64OP(OP_XOR, ah, bh); break;
    case T_EQ:
    case T_NE:
        {
            u32 sq31_ = I64OP(OP_XOR, ah, bh);
            u32 sq32_ = I64OP(OP_XOR, a, b);
            lo = I64OP(OP_OR, sq32_, sq31_);
        }
        set_expr(l, ty_int, ir_ins(F, op == T_EQ ? OP_EQ : OP_NE, IT_I32, lo, K64(0)), 0);
        return;
    case T_LT: case T_GT: case T_LE: case T_GE: {
        int strict, lohalf;
        u32 x = a, xh = ah, y = b, yh = bh, t;
        if (op == T_GT || op == T_LE) { /* a > b is b < a; a <= b is !(b < a) */
            x = b; xh = bh; y = a; yh = ah;
        }
        strict = uns ? OP_ULT : OP_SLT;
        lohalf = OP_ULT;
        {
            u32 sq33_ = ir_ins(F, lohalf, IT_I32, x, y);
            u32 sq34_ = ir_ins(F, OP_EQ, IT_I32, xh, yh);
            u32 sq35_ = ir_ins(F, OP_AND, IT_I32, sq34_, sq33_);
            u32 sq36_ = ir_ins(F, strict, IT_I32, xh, yh);
            t = ir_ins(F, OP_OR, IT_I32, sq36_, sq35_);
        }
        if (op == T_LE || op == T_GE)
            t = ir_ins(F, OP_EQ, IT_I32, t, ir_const(F, IT_I32, 0));
        set_expr(l, ty_int, t, 0);
        return;
    }
    case T_SLASH:
    case T_PERCENT: {
        /* by the C library: quotient and remainder into four doublewords */
        u32 slot = ir_new_slot(F, 32, 8), args[6], id = intern_cstr("__mcc_divmod128"), off = op == T_SLASH ? 0 : 16;
        Sym *ls;
        names_reserve(id);
        ls = gsyms[id];
        if (!ls) {
            ls = new_sym(id, SK_VAR, type_func(ty_void, 0, 0, 0, 0, 1));
            gsyms[id] = ls;
        }
        args[0] = ir_slot_addr(F, slot, 0);
        args[1] = a;
        args[2] = ah;
        args[3] = b;
        args[4] = bh;
        args[5] = ir_const(F, IT_I32, (u64)!uns);
        ir_call(F, IT_VOID, ir_addr(F, sym_obj(ls), 0), args, 6, 0xffffffffU, 0);
        lo = ir_load(F, IT_I64, M_64, ir_slot_addr(F, slot, (i32)off));
        hi = ir_load(F, IT_I64, M_64, ir_slot_addr(F, slot, (i32)off + 8));
        break;
    }
    default:
        error_at(loc, "'%s' is not supported on 128-bit integers", tok_names[op]);
    }
    l->v = lo;
    l->hi = hi;
}

static void binop(int op, Expr *l, Expr *r, u32 loc)
{
    Type *t;
    int it, irop = 0, isf, uns;

    if (type_is_128(l->ty) || (type_is_128(r->ty) && op != T_SHL && op != T_SHR && type_is_int(l->ty))) {
        binop128(op, l, r, loc);
        return;
    }
    if (VK(l->ty) || VK(r->ty)) {
        if (VK(l->ty) == 2 || VK(r->ty) == 2) {
            cx_binop(op, l, r, loc);
        } else {
            vec_binop(op, l, r, loc);
        }
        return;
    }

    if (op == T_PLUS || op == T_MINUS) {
        if (l->ty->kind == TY_PTR || r->ty->kind == TY_PTR) {
            u64 size;
            u32 vsize = 0; /* the size of what is pointed to, when only the running program knows it */
            if (op == T_PLUS && l->ty->kind != TY_PTR) {
                Expr tmp = *l;
                *l = *r;
                *r = tmp;
            }
            if (l->ty->base->kind == TY_VOID || l->ty->base->kind == TY_FUNC)
                size = 1;
            else if (l->ty->base->kind == TY_ARRAY && l->ty->base->vslot)
                vsize = ir_load(F, IT_I64, M_64, ir_slot_addr(F, l->ty->base->vslot - 1, 0));
            else if (!type_complete(l->ty->base))
                error_at(loc, "arithmetic on pointer to incomplete type");
            size = l->ty->base->kind == TY_VOID || l->ty->base->kind == TY_FUNC ? 1 : type_size(l->ty->base);
            if (r->ty->kind == TY_PTR) {
                if (op != T_MINUS)
                    error_at(loc, "invalid operands to binary +");
                ptr_pair(l->ty, r->ty, 0, loc, "subtraction");
                l->v = ir_ins(F, OP_SUB, IT_I64, l->v, r->v);
                if (vsize)
                    l->v = ir_ins(F, OP_SDIV, IT_I64, l->v, vsize);
                else if (size != 1)
                    l->v = ir_ins(F, OP_SDIV, IT_I64, l->v, ir_const(F, IT_I64, size));
                l->ty = ty_long;
                return;
            }
            if (!type_is_int(r->ty))
                error_at(loc, "invalid operands to pointer arithmetic");
            /* p + (a + b), where a + b was an int's sum just now (one that does not wrap): p + a + b, each made
               wider by itself: a constant goes into the address, what does not change in a loop is added
               outside it, and a loop's counter is an index by itself. (Host code: only with MCC_WIDEN, the loops that
                   gain being fewer than the indices that cost an addition more.) */
            {
                u64 nk = 0;
                if (opt_nowiden != 1 && !opt_wrapv && !vsize && r->ty->kind == TY_INT && is_nsw(r->v) &&
                    (F->ins[r->v].op == OP_ADD || F->ins[r->v].op == OP_SUB) && F->ins[r->v].ty == IT_I32 &&
                    (opt_dev_parse ? ir_is_const(F, F->ins[r->v].b, &nk) : opt_nowiden == 2)) {
                    l->v = add_index(l->v, r->v, op != T_PLUS, size, opt_dev_parse ? 1 : 4);
                    return;
                }
                (void)nk;
            }
            convert(r, ty_long);
            r->v = ir_ins(F, OP_MUL, IT_I64, r->v, vsize ? vsize : ir_const(F, IT_I64, size));
            {
                u32 p0 = l->v;
                l->v = ir_ins(F, op == T_PLUS ? OP_ADD : OP_SUB, IT_I64, l->v, r->v);
                if (ub_on(SAN_PTROVF))
                    ub_ptradd(p0, op == T_PLUS ? r->v : ir_ins(F, OP_NEG, IT_I64, r->v, 0), l->v, loc);
            }
            return;
        }
    }
    if (op == T_SHL || op == T_SHR) {
        if (!type_is_int(l->ty) || !type_is_int(r->ty))
            error_at(loc, "invalid operands to shift");
        convert(l, type_promote(l->ty));
        convert(r, type_ir(l->ty) == IT_I64 ? ty_long : ty_int);
        it = type_ir(l->ty);
        if (opt_san & (SAN_SHIFT_EXP | SAN_SHIFT_BASE))
            ub_shift(op == T_SHL, l->ty, l->v, r->v, loc);
        l->v = ir_ins(F, op == T_SHL ? OP_SHL : type_is_unsigned(l->ty) ? OP_SHR : OP_SAR, it, l->v, r->v);
        return;
    }
    if (op >= T_LT && op <= T_NE && (l->ty->kind == TY_PTR || r->ty->kind == TY_PTR)) {
        if (!opt_cxx) {
            /* C: a pointer is compared with a pointer, or (==, !=) with a null pointer constant */
            if (l->ty->kind == TY_PTR && r->ty->kind == TY_PTR)
                ptr_pair(l->ty, r->ty, op == T_EQ || op == T_NE, loc, "comparison");
            else if (type_is_int(l->ty->kind == TY_PTR ? r->ty : l->ty) && !is_null_const(l->ty->kind == TY_PTR ? r : l) &&
                     !(opt_permissive & PERM_INT_CONV_QUIET))
                warn_at(loc, "comparison between a pointer and an integer");
        }
        if (l->ty->kind != TY_PTR)
            convert(l, r->ty);
        if (r->ty->kind != TY_PTR)
            convert(r, l->ty);
        switch (op) {
        case T_LT: irop = OP_ULT; break;
        case T_GT: irop = OP_UGT; break;
        case T_LE: irop = OP_ULE; break;
        case T_GE: irop = OP_UGE; break;
        case T_EQ: irop = OP_EQ; break;
        default: irop = OP_NE; break;
        }
        if (F == const_func && (irop == OP_EQ || irop == OP_NE)) {
            /* in a constant: the address of an object is not null */
            u64 c;
            if ((F->ins[l->v].op == OP_ADDR && ir_is_const(F, r->v, &c) && c == 0) ||
                (F->ins[r->v].op == OP_ADDR && ir_is_const(F, l->v, &c) && c == 0)) {
                set_int(l, ty_int, irop == OP_NE);
                return;
            }
        }
        l->v = ir_ins(F, irop, IT_I32, l->v, r->v);
        l->ty = ty_int;
        return;
    }
    if (!type_is_arith(l->ty) || !type_is_arith(r->ty))
        error_at(loc, "invalid operands to binary '%s'", tok_names[op]);
    t = type_usual(l->ty, r->ty);
    isf = type_is_float(t);
    uns = type_is_unsigned(t);
    if (uns && op >= T_LT && op <= T_NE && !l->bitwidth && !r->bitwidth && warn_on(W_SIGN_COMPARE) && live() &&
        type_is_unsigned(type_promote(l->ty)) != type_is_unsigned(type_promote(r->ty)) &&
        !nonneg(type_is_unsigned(type_promote(l->ty)) ? r : l))
        warnw(W_SIGN_COMPARE, loc, "comparison of a signed and an unsigned integer: the signed one is taken as unsigned");
    if (isf && (op == T_PERCENT || op == T_AMP || op == T_PIPE || op == T_CARET))
        error_at(loc, "invalid operands to binary '%s'", tok_names[op]);
    convert(l, t);
    convert(r, t);
    it = type_ir(t);
    switch (op) {
    case T_STAR: irop = isf ? OP_FMUL : OP_MUL; break;
    case T_SLASH: irop = isf ? OP_FDIV : uns ? OP_UDIV : OP_SDIV; break;
    case T_PERCENT: irop = uns ? OP_UREM : OP_SREM; break;
    case T_PLUS: irop = isf ? OP_FADD : OP_ADD; break;
    case T_MINUS: irop = isf ? OP_FSUB : OP_SUB; break;
    case T_AMP: irop = OP_AND; break;
    case T_PIPE: irop = OP_OR; break;
    case T_CARET: irop = OP_XOR; break;
    case T_LT: irop = isf ? OP_FLT : uns ? OP_ULT : OP_SLT; break;
    case T_GT: irop = isf ? OP_FGT : uns ? OP_UGT : OP_SGT; break;
    case T_LE: irop = isf ? OP_FLE : uns ? OP_ULE : OP_SLE; break;
    case T_GE: irop = isf ? OP_FGE : uns ? OP_UGE : OP_SGE; break;
    case T_EQ: irop = isf ? OP_FEQ : OP_EQ; break;
    case T_NE: irop = isf ? OP_FNE : OP_NE; break;
    }
    if (op >= T_LT && op <= T_NE) {
        l->v = ir_ins(F, irop, IT_I32, l->v, r->v);
        l->ty = ty_int;
    } else {
        {
            u32 la = l->v, rb = r->v;
            Ins *ni;
            u64 c1, c2;
            u32 nins0;
            if (opt_san && (irop == OP_SDIV || irop == OP_UDIV || irop == OP_SREM || irop == OP_UREM))
                rb = r->v = ub_div(t, l->v, r->v, loc);
            if (irop == OP_FDIV && ub_on(SAN_FDIVZERO))
                ub_check(SAN_FDIVZERO, ir_ins(F, OP_FEQ, IT_I32, r->v, ir_fconst(F, it, 0.0)), 'D', 0, t, 0, l->v, 0, loc);
            nins0 = F->nins;
            l->v = ir_ins(F, irop, it, l->v, r->v);
            if (opt_san & SAN_SIGNED)
                ub_arith(irop, t, la, rb, l->v, loc);
            ni = &F->ins[l->v];
            if (cx_fn_parse && l->v >= nins0 && ni->blk && (irop == OP_ADD || irop == OP_SUB || irop == OP_MUL) &&
                type_is_int(t) && !type_is_unsigned(t) && t->kind != TY_BOOL && !type_is_128(t))
                cx_signed(l->v);
            if ((irop == OP_ADD || irop == OP_SUB) && t->kind == TY_INT &&
                ((ni->op == irop && ((ni->a == la && ni->b == rb) || (irop == OP_ADD && ni->a == rb && ni->b == la))) ||
                 (irop == OP_SUB && ni->op == OP_ADD && ni->a == la && ir_is_const(F, rb, &c1) && ir_is_const(F, ni->b, &c2) &&
                  (u32)c2 == (u32)(0 - c1) && (u32)c1 != 0x80000000UL))) {
                if (l->v >= nins0 && ni->blk && it == IT_I32 && opt_arch == ARCH_X64 && !cur_fn_dev && !opt_dev_parse && !opt_cuda &&
                    !opt_wrapv)
                    ni->flags |= IF_NSW;
                if (l->v >= nins0 && ni->blk && it == IT_I32 && (cur_fn_dev || opt_dev_parse) && !opt_wrapv && !opt_nonswd)
                    ni->flags |= IF_NSWD;
                nsw_vals[nsw_at % NNSW] = l->v;
                nsw_fns[nsw_at % NNSW] = F;
                nsw_blks[nsw_at++ % NNSW] = F->cur;
            }
            /* an int product of the program's did not wrap either (x86-64 host; it may stand as a shift: i * 16):
               opt.c's iv_widen carries a sign extension through it, (long)((j * 256 + k) * 16) */
            if (irop == OP_MUL && t->kind == TY_INT && it == IT_I32 && l->v >= nins0 && ni->blk && opt_arch == ARCH_X64 &&
                !cur_fn_dev && !opt_dev_parse && !opt_cuda && !opt_wrapv &&
                ((ni->op == OP_MUL && ((ni->a == la && ni->b == rb) || (ni->a == rb && ni->b == la))) ||
                 (ni->op == OP_SHL && (ni->a == la || ni->a == rb) && ir_is_const(F, ni->b, &c1) && c1 < 31)))
                ni->flags |= IF_NSW;
        }
        if (t->kind == TY_FLOAT16)
            l->v = h_round(l->v);
        else if (t->kind == TY_BF16)
            l->v = rt_call("__mcc_froundbf", ty_float, ty_float, l->v);
    }
}

/* ---- expressions ---- */

static u32 new_temp(Type *t)
{
    return ir_slot_addr(F, ir_new_slot(F, type_size(t), type_align(t)), 0);
}

/* ---- half floats, vectors and complex numbers ---- */

static u32 rt_call(const char *name, Type *ret, Type *pt, u32 arg);

/* _Float16: its bits (in an int) as a float, a float as its bits, a float rounded to it; F16C instructions in
   x86-64 host code that may use them, else calls */
static int f16c_here(void)
{
    return opt_f16c && opt_arch == ARCH_X64 && !cur_fn_dev;
}

static u32 h2f(u32 bits)
{
    if (f16c_here())
        return xi_call("cvtsh_ss", IT_F32, bits, 0, 0, 1);
    return rt_call("__mcc_h2f", ty_float, ty_uint, bits);
}

static u32 f2h(u32 v)
{
    if (f16c_here())
        return xi_call("cvtss_sh", IT_I32, v, ir_const(F, IT_I32, 0), 0, 2);
    return rt_call("__mcc_f2h", ty_uint, ty_float, v);
}

static u32 h_round(u32 v)
{
    if (f16c_here())
        return h2f(f2h(v));
    return rt_call("__mcc_fround16", ty_float, ty_float, v);
}

/* -fcheck-assume: the code for an assumption found false: "FILE:LINE: assumption failed: EXPR" on standard error,
   then abort. The line is made here, whole, so nothing but write and abort is asked of the C library the program
   is linked with (static-work/SPEC.md names a function __mcc_assume_fail(file, line, expr) for this; it would have
   to be in every C library mcc links with). */
static u32 rt_call(const char *name, Type *ret, Type *pt, u32 arg);
static u32 string_sym(const u8 *data, size_t len);
static void assume_failed(u32 loc, const char *expr)
{
    const char *file = "?";
    u32 line = 0, col = 0, id = intern_cstr("write"), args[3];
    char num[16];
    Buf m;
    Sym *s;
    memset(&m, 0, sizeof m);
    loc_decode(loc, &file, &line, &col);
    sprintf(num, ":%lu: ", (unsigned long)line);
    buf_put(&m, file, strlen(file));
    buf_put(&m, num, strlen(num));
    buf_put(&m, "assumption failed: ", 19);
    buf_put(&m, expr, strlen(expr));
    buf_u8(&m, '\n');
    names_reserve(id);
    s = gsyms[id];
    if (!s) {
        Type **ps = (Type **)arena_alloc(&A, 3 * sizeof(Type *));
        ps[0] = ty_int;
        ps[1] = type_ptr(ty_void);
        ps[2] = ty_ulong;
        s = new_sym(id, SK_VAR, type_func(ty_long, ps, 0, 3, 0, 0));
        gsyms[id] = s;
    }
    args[0] = ir_const(F, IT_I32, 2);
    args[1] = ir_addr(F, string_sym(m.p, m.len), 0);
    args[2] = ir_const(F, IT_I64, m.len);
    ir_call(F, IT_I64, ir_addr(F, sym_obj(s), 0), args, 3, 0xffffffffU, 0);
    rt_call("abort", ty_void, ty_int, ir_const(F, IT_I32, 0));
    free(m.p);
}

/* A call of a library function of one argument. */
static u32 rt_call(const char *name, Type *ret, Type *pt, u32 arg)
{
    u32 id = intern_cstr(name);
    Sym *s;
    names_reserve(id);
    s = gsyms[id];
    if (!s) {
        Type **ps = (Type **)arena_alloc(&A, sizeof(Type *));
        ps[0] = pt;
        s = new_sym(id, SK_VAR, type_func(ret, ps, 0, 1, 0, 0));
        gsyms[id] = s;
    }
    return ir_call(F, type_ir(ret), ir_addr(F, sym_obj(s), 0), &arg, 1, 0xffffffffU, 0);
}

/* A _Float16 lives in memory as its 16 bits and in registers as a float. */
/* t as the type of (a part of) a member of a union, or of a may_alias type: its scalars are Q_PUN */
static Type *type_pun(Type *t)
{
    if (t->kind == TY_ARRAY) {
        Type *b = type_pun(t->base), *a;
        if (b == t->base)
            return t;
        a = (Type *)arena_alloc(&A, sizeof(Type));
        *a = *t;
        a->base = b;
        a->ptr_to = 0;
        return a;
    }
    return type_qual(t, Q_PUN);
}

/* 1: the member of record t called name is, or is inside, a member of a union; -1: there is none */
static int member_puns(Type *t, u32 name)
{
    Field *f;
    int u = t->kind == TY_UNION, r;
    for (f = t->canon->fields; f; f = f->next) {
        if (f->name == name)
            return u;
        if (!f->name && type_is_record(f->ty) && (r = member_puns(f->ty, name)) >= 0)
            return r | u;
    }
    return -1;
}

/* host code: the loads and stores of a Q_PUN type say so (IF_PUN) */
static int cur_fn_pun; /* the function being read has __attribute__((optimize("-fno-strict-aliasing"))) */
#define PUN_ON(t) (ir_mem_flags = (u8)((((t)->quals & Q_PUN) || cur_fn_pun) && !cur_fn_dev ? IF_PUN : 0))

static u32 load_val(Type *t, u32 addr)
{
    u32 v;
    if (t->kind == TY_FLOAT16)
        return h2f(ir_load(F, IT_I32, M_16U, addr));
    if (t->kind == TY_BF16)
        return rt_call("__mcc_bf2f", ty_float, ty_uint, ir_load(F, IT_I32, M_16U, addr));
    PUN_ON(t);
    v = ir_load(F, type_ir(t), type_mem(t), addr);
    ir_mem_flags = 0;
    return v;
}

static void store_val(Type *t, u32 addr, u32 v)
{
    if (t->kind == TY_FLOAT16)
        v = f2h(v);
    else if (t->kind == TY_BF16)
        v = rt_call("__mcc_f2bf", ty_uint, ty_float, v);
    PUN_ON(t);
    ir_store(F, type_mem(t), addr, v);
    ir_mem_flags = 0;
}

typedef struct VecType {
    Type *elem, *ty;
    u32 n;
    int vkind;
    struct VecType *next;
} VecType;

static VecType *vectypes;

/* Member names are unique in a structure or union, those of its anonymous structure and union members
   included (C23 6.7.2.1): two of one name were taken, and a read of either found the first - "int reach;" and
   "double reach;" aliased. An error that names both places. */
static void fields_collect(Field *f, Field ***v, int *n, int *cap)
{
    for (; f; f = f->next) {
        if (!f->name && f->ty && type_is_record(f->ty) && f->ty->canon) {
            fields_collect(f->ty->canon->fields, v, n, cap);
            continue;
        }
        if (!f->name)
            continue;
        if (*n == *cap) {
            *cap = *cap ? 2 * *cap : 32;
            *v = (Field **)realloc(*v, (size_t)*cap * sizeof **v);
        }
        (*v)[(*n)++] = f;
    }
}

static void fields_unique(Field *head)
{
    Field **v = 0;
    int n = 0, cap = 0, i, j;
    fields_collect(head, &v, &n, &cap);
    for (i = 1; i < n; i++)
        for (j = 0; j < i; j++)
            if (v[i]->name == v[j]->name)
                error_note(v[i]->loc, v[j]->loc, "the first declaration of it is here", "duplicate member '%s'", intern_str(v[i]->name));
    free(v);
}

/* The vector (vkind 1) or complex (2) type of n elements: a struct holding an array. */
static Type *type_vector(Type *elem, u32 n, int vkind)
{
    VecType *v;
    Field *f;
    Type *t;
    elem = unqual(elem);
    for (v = vectypes; v; v = v->next)
        if (v->elem == elem && v->n == n && v->vkind == vkind)
            return v->ty;
    if (!type_is_arith(elem) || n == 0)
        error_at(tok.loc, "invalid vector type");
    t = type_record(TY_STRUCT, 0);
    f = (Field *)arena_alloc(&A, sizeof(Field));
    memset(f, 0, sizeof *f);
    f->name = intern_cstr("__v");
    f->ty = type_array(elem, n, 1);
    {
        /* a GNU vector is aligned to its size (as GCC does), up to 64 bytes; a complex number to its parts */
        u64 sz = type_size(elem) * n;
        type_layout(t, f, 0, vkind == 1 && sz <= 64 && !(sz & (sz - 1)) ? (u32)sz : 0);
    }
    t->vkind = (u8)vkind;
    t->base = elem;
    t->len = n;
    v = (VecType *)arena_alloc(&A, sizeof(VecType));
    v->elem = elem;
    v->n = n;
    v->vkind = vkind;
    v->ty = t;
    v->next = vectypes;
    vectypes = v;
    return t;
}

/* Element i of the vector or complex value v, as an lvalue. */
static void vec_elem(const Expr *v, u32 i, Expr *out)
{
    Type *et = v->ty->canon->base;
    set_expr(out, et, ir_ins(F, OP_ADD, IT_I64, v->v, ir_const(F, IT_I64, i * type_size(et))), 1);
}

static void vec_put(u32 tmp, Type *et, u32 i, u32 v)
{
    Expr d;
    set_expr(&d, et, ir_ins(F, OP_ADD, IT_I64, tmp, ir_const(F, IT_I64, i * type_size(et))), 1);
    store(&d, v);
}

static Type *int_of_size(u64 size)
{
    return size == 1 ? ty_schar : size == 2 ? ty_short : size == 4 ? ty_int : ty_long;
}

/* Vector arithmetic, element by element; a scalar operand stands for a vector of it. */
static void vec_binop(int op, Expr *l, Expr *r, u32 loc)
{
    Type *vt = VK(l->ty) ? l->ty->canon : r->ty->canon, *rt = vt;
    u32 n = (u32)vt->len, i, tmp;
    int cmp = op >= T_LT && op <= T_NE;
    if (VK(l->ty) && VK(r->ty) && l->ty->canon->len != r->ty->canon->len)
        error_at(loc, "vector operands differ in length");
    if ((!VK(l->ty) && !type_is_arith(l->ty)) || (!VK(r->ty) && !type_is_arith(r->ty)))
        error_at(loc, "invalid operands to binary '%s'", tok_names[op]);
    /* (elements of 128 bits are no lanes of a register: each is worked out as the scalar it is; they were taken for
       64-bit lanes and the upper halves left as they were) */
    if (!type_is_128(vt->base)) {
        if (vec_binop_x64(op, l, r))
            return;
        if (vec_binop_parts(op, l, r))
            return;
    }
    if (cmp)
        rt = type_vector(type_is_128(vt->base) ? vt->base : int_of_size(type_size(vt->base)), n, 1);
    tmp = new_temp(rt);
    for (i = 0; i < n; i++) {
        Expr a, b;
        if (VK(l->ty)) {
            vec_elem(l, i, &a);
            rvalue(&a);
        } else {
            a = *l;
        }
        if (VK(r->ty)) {
            vec_elem(r, i, &b);
            rvalue(&b);
        } else {
            b = *r;
        }
        binop(op, &a, &b, loc);
        if (cmp) {
            a.v = ir_ins(F, OP_NEG, IT_I32, a.v, 0);
            a.ty = ty_int;
        }
        convert(&a, rt->base);
        if (type_is_128(rt->base)) {
            Expr d;
            set_expr(&d, rt->base, ir_ins(F, OP_ADD, IT_I64, tmp, ir_const(F, IT_I64, i * type_size(rt->base))), 1);
            store_expr(&d, &a); /* (both halves) */
        } else {
            vec_put(tmp, rt->base, i, a.v);
        }
    }
    set_expr(l, rt, tmp, 0);
}

static void vec_unary(int op, Expr *e)
{
    Type *vt = e->ty->canon, *et = vt->base;
    u32 n = (u32)vt->len, i, tmp;
    if (type_is_128(et) && (op == T_MINUS || op == T_TILDE)) {
        /* -v is 0 - v, ~v is v ^ -1, element by element (vec_binop) */
        Expr k;
        set_int(&k, ty_int, op == T_MINUS ? 0 : (u64)-1);
        if (op == T_MINUS) {
            Expr v = *e;
            *e = k;
            vec_binop(T_MINUS, e, &v, tok.loc);
        } else {
            vec_binop(T_CARET, e, &k, tok.loc);
        }
        return;
    }
    if (vec_unary_x64(op, e))
        return;
    if (vec_unary_parts(op, e))
        return;
    tmp = new_temp(vt);
    for (i = 0; i < n; i++) {
        Expr a;
        vec_elem(e, i, &a);
        rvalue(&a);
        if (op == T_MINUS)
            a.v = ir_ins(F, type_is_float(et) ? OP_FNEG : OP_NEG, type_ir(et), a.v, 0);
        else if (op == T_TILDE)
            a.v = ir_ins(F, OP_NOT, type_ir(et), a.v, 0);
        vec_put(tmp, et, i, a.v);
    }
    set_expr(e, vt, tmp, 0);
}

/* The real and imaginary parts of e, complex or real, as values of type et. */
static void cx_parts(Expr *e, Type *et, u32 *re, u32 *im)
{
    Expr a;
    if (VK(e->ty) == 2) {
        vec_elem(e, 0, &a);
        rvalue(&a);
        convert(&a, et);
        *re = a.v;
        vec_elem(e, 1, &a);
        rvalue(&a);
        convert(&a, et);
        *im = a.v;
    } else {
        a = *e;
        if (!type_is_arith(a.ty))
            error_at(tok.loc, "invalid operand to complex arithmetic");
        convert(&a, et);
        *re = a.v;
        *im = ir_fconst(F, type_ir(et), 0.0);
    }
}

static void cx_make(Expr *e, Type *ct, u32 re, u32 im)
{
    u32 tmp = new_temp(ct);
    vec_put(tmp, ct->base, 0, re);
    vec_put(tmp, ct->base, 1, im);
    set_expr(e, ct, tmp, 0);
}

static void cx_binop(int op, Expr *l, Expr *r, u32 loc)
{
    Type *lt = VK(l->ty) == 2 ? l->ty->canon->base : l->ty, *rt = VK(r->ty) == 2 ? r->ty->canon->base : r->ty, *et;
    u32 a, b, c, d, re, im, p, q;
    int it;
    if (VK(l->ty) == 1 || VK(r->ty) == 1 || !type_is_arith(lt) || !type_is_arith(rt))
        error_at(loc, "invalid operands to binary '%s'", tok_names[op]);
    et = type_usual(lt, rt);
    if (!type_is_float(et) || et->kind <= TY_FLOAT16)
        et = ty_double;
    it = type_ir(et);
    cx_parts(l, et, &a, &b);
    cx_parts(r, et, &c, &d);
#define FOP(o, x, y) ir_ins(F, o, it, x, y)
    switch (op) {
    case T_PLUS:
        re = FOP(OP_FADD, a, c);
        im = FOP(OP_FADD, b, d);
        break;
    case T_MINUS:
        re = FOP(OP_FSUB, a, c);
        im = FOP(OP_FSUB, b, d);
        break;
    case T_STAR:
        /* (one instruction a statement: the order of two calls in one expression is the host compiler's choice,
           and the code we write must not depend on who built us: tests/fastrepro.sh) */
        p = FOP(OP_FMUL, a, c);
        q = FOP(OP_FMUL, b, d);
        re = FOP(OP_FSUB, p, q);
        p = FOP(OP_FMUL, a, d);
        q = FOP(OP_FMUL, b, c);
        im = FOP(OP_FADD, p, q);
        break;
    case T_SLASH: {
        u32 den;
        p = FOP(OP_FMUL, c, c);
        q = FOP(OP_FMUL, d, d);
        den = FOP(OP_FADD, p, q);
        p = FOP(OP_FMUL, a, c);
        q = FOP(OP_FMUL, b, d);
        re = FOP(OP_FDIV, FOP(OP_FADD, p, q), den);
        p = FOP(OP_FMUL, b, c);
        q = FOP(OP_FMUL, a, d);
        im = FOP(OP_FDIV, FOP(OP_FSUB, p, q), den);
        break;
    }
    case T_EQ:
    case T_NE:
        {
            u32 sq37_ = ir_ins(F, OP_FEQ, IT_I32, b, d);
            u32 sq38_ = ir_ins(F, OP_FEQ, IT_I32, a, c);
            re = ir_ins(F, OP_AND, IT_I32, sq38_, sq37_);
        }
        if (op == T_NE)
            re = ir_ins(F, OP_XOR, IT_I32, re, ir_const(F, IT_I32, 1));
        set_expr(l, ty_int, re, 0);
        return;
    default:
        error_at(loc, "invalid operands to binary '%s'", tok_names[op]);
        return;
    }
#undef FOP
    cx_make(l, type_vector(et, 2, 2), re, im);
}

/* One of the two types is complex and they are not the same type: a conversion is due. */
static int special_pair(Type *to, Type *from)
{
    if (opt_cxx && to->kind == TY_PTR && to->base->kind == TY_FUNC && from->kind == TY_STRUCT && from->canon->lam)
        return 1;
    if (VK(to) != 2 && VK(from) != 2)
        return 0;
    return !(VK(to) == 2 && VK(from) == 2 && to->canon == from->canon);
}

/* The conversions convert() leaves to this: to and from complex types, and half floats. */
static int special_convert(Expr *e, Type *to)
{
    Type *from = e->ty;
    if (opt_cxx && to->kind == TY_PTR && to->base->kind == TY_FUNC && from->kind == TY_STRUCT && from->canon->lam) {
        lambda_to_fn(e, to);
        return 1;
    }
    if (VK(to) == 2) {
        u32 re, im;
        if (VK(from) == 2 && from->canon == to->canon) {
            e->ty = to;
            return 1;
        }
        cx_parts(e, to->canon->base, &re, &im);
        cx_make(e, to->canon, re, im);
        return 1;
    }
    if (VK(from) == 2 && (type_is_arith(to) || to->kind == TY_PTR)) {
        Expr a;
        vec_elem(e, 0, &a);
        rvalue(&a);
        convert(&a, to);
        *e = a;
        return 1;
    }
    if (to->kind == TY_BF16) {
        if (from->kind == TY_BF16) {
            e->ty = to;
            return 1;
        }
        if (!type_is_arith(from))
            return 0;
        convert(e, ty_float);
        e->v = rt_call("__mcc_froundbf", ty_float, ty_float, e->v);
        e->ty = to;
        return 1;
    }
    if (to->kind == TY_FLOAT16) {
        if (from->kind == TY_FLOAT16) {
            e->ty = to;
            return 1;
        }
        if (!type_is_arith(from))
            return 0;
        if (from->kind == TY_DOUBLE || from->kind == TY_LDOUBLE) {
            e->v = rt_call("__mcc_dround16", ty_float, ty_double, e->v);
        } else {
            convert(e, ty_float);
            e->v = h_round(e->v);
        }
        e->ty = to;
        return 1;
    }
    if (from->kind == TY_FLOAT16 || from->kind == TY_BF16)
        e->ty = ty_float; /* the same value */
    return 0;
}

/* An anonymous read-only object holding a string literal. */
typedef struct StrLit {
    u32 hash, sym, len;
    u64 off;
} StrLit;

static StrLit *strlits; /* literals of this translation unit, hashed: equal ones share storage */
static u32 nstrlits, cap_strlits;

/* a constant of len bytes, aligned to align (a wide string: its element's size), shared with an equal one */
static u32 string_sym_al(const u8 *data, size_t len, u32 align)
{
    u32 h = HASH_INIT, k, mask;
    u64 off;
    StrLit *e;
    for (k = 0; k < len; k++)
        h = HASH_STEP(h, data[k]);
    if (nstrlits * 2 >= cap_strlits) {
        u32 cap = cap_strlits ? cap_strlits * 2 : 256;
        StrLit *tab = (StrLit *)xmalloc(cap * sizeof(StrLit));
        memset(tab, 0, cap * sizeof(StrLit));
        for (k = 0; k < cap_strlits; k++) {
            u32 j;
            if (!strlits[k].sym)
                continue;
            for (j = strlits[k].hash & (cap - 1); tab[j].sym; j = (j + 1) & (cap - 1))
                ;
            tab[j] = strlits[k];
        }
        free(strlits);
        strlits = tab;
        cap_strlits = cap;
    }
    mask = cap_strlits - 1;
    for (k = h & mask; strlits[k].sym; k = (k + 1) & mask) {
        e = &strlits[k];
        if (e->hash == h && e->len == len && e->off % align == 0 && memcmp(O->sec[SEC_CONST].p + e->off, data, len) == 0)
            return e->sym - 1;
    }
    off = obj_reserve(O, SEC_CONST, len, align);
    buf_put(&O->sec[SEC_CONST], data, len);
    e = &strlits[k];
    e->hash = h;
    e->len = (u32)len;
    e->off = off;
    e->sym = obj_add_sym(O, 0, SEC_CONST, off, 0) + 1;
    O->syms[e->sym - 1].dsize = len;
    nstrlits++;
    return e->sym - 1;
}

static u32 string_sym(const u8 *data, size_t len)
{
    return string_sym_al(data, len, 1);
}

/* The byte at an offset in a string literal, so that "abc"[1] is a constant. */
static int strlit_byte(u32 sym, i64 off, u32 *byte)
{
    u32 k;
    if (O->syms[sym].name || O->syms[sym].sec != SEC_CONST || off < 0)
        return 0;
    for (k = 0; k < cap_strlits; k++)
        if (strlits[k].sym == sym + 1 && (u64)off < strlits[k].len) {
            *byte = O->sec[SEC_CONST].p[strlits[k].off + (u64)off];
            return 1;
        }
    return 0;
}

/* Reads adjacent string literal tokens into b, including the terminator. */
/* The string literals at the token, as one string with its terminator. Returns its kind (lex_prefix: 0 or 4 bytes,
   2 units of 16 bits, 1 or 3 of 32): the prefix of the first literal that has one holds for all of them. */
static int string_literal(Buf *b)
{
    Token st[16], *more = 0;
    u32 n = 0, cap = 16, k;
    int kind = 0;
    while (tok.kind == T_STR) {
        if (n == cap) {
            Token *m = (Token *)xmalloc(cap * 2 * sizeof(Token));
            memcpy(m, more ? more : st, n * sizeof(Token));
            free(more);
            more = m;
            cap *= 2;
        }
        (more ? more : st)[n++] = tok;
        if (!kind)
            kind = lex_prefix(&tok);
        next();
    }
    for (k = 0; k < n; k++)
        lex_string_as(&(more ? more : st)[k], kind, b);
    free(more);
    if (kind == 1 || kind == 3)
        buf_u32(b, 0);
    else {
        buf_u8(b, 0);
        if (kind == 2)
            buf_u8(b, 0);
    }
    return kind;
}

/* the width in bytes of a unit of the string literal at the token (which may go on in further tokens: the first
   prefix among them says) */
static u32 str_unit(const Token *t)
{
    int k = lex_prefix(t);
    return k == 1 || k == 3 ? 4 : k == 2 ? 2 : 1;
}

/* Linux passes a record of up to 16 bytes as its one or two doublewords,
   in registers if both fit, and returns it in x0 and x1. The number of
   doublewords, or 0 if the record goes by address. */
static u32 x64_rec(Type *t, int *sse);

static u32 abi_words(Type *t)
{
    u64 size;
    if (opt_target != TARGET_LINUX || !type_is_record(t) || !type_complete(t))
        return 0;
    if (opt_arch == ARCH_X64)
        return x64_rec(t, 0);
    size = type_size(t);
    return size > 16 ? 0 : (u32)((size + 7) / 8);
}

/* The doubleword at off of the size bytes at addr; nothing past them is read. */
static u32 record_word(u32 addr, u64 size, u32 off)
{
    static const u8 piece[] = {4, 2, 1}, mem[] = {M_32, M_16U, M_8U};
    u64 rem = size - off, pos = 0;
    u32 v = 0, k;
    if (rem >= 8)
        return ir_load(F, IT_I64, M_64, ir_ins(F, OP_ADD, IT_I64, addr, ir_const(F, IT_I64, off)));
    for (k = 0; k < 3; k++)
        if (rem - pos >= piece[k]) {
            u32 x = ir_load(F, IT_I32, mem[k], ir_ins(F, OP_ADD, IT_I64, addr, ir_const(F, IT_I64, off + pos)));
            x = ir_ins(F, OP_ZEXT32, IT_I64, x, 0);
            if (pos)
                x = ir_ins(F, OP_SHL, IT_I64, x, ir_const(F, IT_I64, 8 * pos));
            v = v ? ir_ins(F, OP_OR, IT_I64, v, x) : x;
            pos += piece[k];
        }
    return v;
}

/* Linux leaves the upper bits of a narrow argument or result undefined: whoever reads it extends it. */
static u32 abi_extend(Type *t, u32 v)
{
    u64 size;
    if (opt_target != TARGET_LINUX || !type_is_int(t) || (size = type_size(t)) > 2)
        return v;
    if (t->kind == TY_BOOL || type_is_unsigned(t))
        return ir_ins(F, size == 1 ? OP_ZEXT8 : OP_ZEXT16, IT_I32, v, 0);
    return ir_ins(F, size == 1 ? OP_SEXT8 : OP_SEXT16, IT_I32, v, 0);
}

/* ---- x86-64: the System V calling convention ----
   A record of up to 16 bytes is one or two eightbytes, each INTEGER or SSE
   by what lies in it, and travels in registers of those classes if enough
   are left for all of it; anything else is copied to the stack (OP_BYVAL at
   a call, a block parameter in the function called). */

/* Marks the classes of the eightbytes t covers at off: 1 SSE, 2 INTEGER; 0 if something is not aligned. */
static int x64_classify(Type *t, u64 off, u8 *cls)
{
    Field *fl;
    u64 k;
    if (VK(t) == 1) {
        /* a vector among other things (a union with an array, say): class SSE whatever its lanes are */
        if (off % 8)
            return 0;
        for (k = 0; k < type_size(t) / 8 && off / 8 + k < 4; k++)
            if (!cls[off / 8 + k])
                cls[off / 8 + k] = 1;
        return 1;
    }
    if (type_is_record(t)) {
        for (fl = t->canon->fields; fl; fl = fl->next) {
            if (fl->bitwidth) {
                cls[(off + fl->off + fl->bitoff / 8) / 8] = 2;
                continue;
            }
            if (!type_complete(fl->ty))
                continue; /* a flexible array member */
            if (!x64_classify(fl->ty, off + fl->off, cls))
                return 0;
        }
        return 1;
    }
    if (t->kind == TY_ARRAY) {
        for (k = 0; k < t->len; k++)
            if (!x64_classify(t->base, off + k * type_size(t->base), cls))
                return 0;
        return 1;
    }
    if (off % type_align(t))
        return 0;
    if (type_is_float(t)) {
        if (!cls[off / 8])
            cls[off / 8] = 1;
    } else {
        cls[off / 8] = 2;
        if (type_is_128(t))
            cls[off / 8 + 1] = 2;
    }
    return 1;
}

/* The number of eightbytes of record t if it travels in registers (sse[k]: eightbyte k is of class SSE), else 0. */
static u32 x64_rec(Type *t, int *sse)
{
    u8 cls[4];
    u64 size;
    if (!type_is_record(t) || !type_complete(t) || vec_abi(t))
        return 0;
    size = type_size(t);
    if (size == 0 || size > 16)
        return 0;
    memset(cls, 0, sizeof cls);
    if (!x64_classify(t, 0, cls))
        return 0;
    if (sse) {
        sse[0] = cls[0] == 1;
        sse[1] = size > 8 && cls[1] == 1;
    }
    return size > 8 ? 2 : 1;
}

/* Eightbyte k of the record of size bytes at addr, as the value that goes in a register. */
static u32 x64_piece(u32 addr, u64 size, u32 k, int sse)
{
    if (!sse)
        return record_word(addr, size, 8 * k);
    addr = ir_ins(F, OP_ADD, IT_I64, addr, ir_const(F, IT_I64, 8 * k));
    return size - 8 * k >= 8 ? ir_load(F, IT_F64, M_F64, addr) : ir_load(F, IT_F32, M_F32, addr);
}

/* x86-64: the alignment a value of type t has among the arguments on the stack: its type's, but a vector of 16
   bytes or more is at a multiple of 16 whatever its type says (the psABI goes by the vector; a type like
   <immintrin.h>'s __m128_u, the vector with aligned(1), was put and looked for 8 bytes off after an odd word:
   gcc.dg/torture/pr35771-1.c) */
static u32 x64_stack_align(Type *t)
{
    u32 al = type_align(t);
    return VK(t) == 1 && type_size(t) >= 16 && al < 16 ? 16 : al;
}

/* The size bytes at addr as an argument that is copied to the stack. */
static u32 x64_byval(u32 addr, u64 size, u32 align)
{
    u32 v = ir_raw(F, OP_BYVAL, IT_I64, addr, (u32)size);
    F->ins[v].c = align;
    if (F->cur)
        ir_append(F, F->cur, v);
    return v;
}

/* A record or 128-bit argument joins args; *ngr and *nfr count the registers taken so far. */
static u32 x64_arg(Expr *a, u32 *args, u32 nargs, u32 *ngr, u32 *nfr)
{
    int sse[2], vm = vec_abi(a->ty);
    u32 words, k, gr = 0, fr = 0;
    u64 size = type_size(a->ty);
    if (vm) {
        /* __m128 / __m256: one xmm / ymm register, or the stack */
        if (*nfr < 8) {
            args[nargs++] = ir_load(F, vec_ity(vm), vm, a->v);
            (*nfr)++;
        } else {
            args[nargs++] = x64_byval(a->v, size, (u32)size);
        }
        return nargs;
    }
    if (type_is_128(a->ty)) {
        if (*ngr + 2 <= 6) {
            args[nargs++] = a->v;
            args[nargs++] = a->hi;
            *ngr += 2;
        } else {
            u32 tmp = new_temp(a->ty);
            ir_store(F, M_64, tmp, a->v);
            ir_store(F, M_64, ir_ins(F, OP_ADD, IT_I64, tmp, ir_const(F, IT_I64, 8)), a->hi);
            args[nargs++] = x64_byval(tmp, 16, 16);
        }
        return nargs;
    }
    if (!size)
        return nargs; /* an empty record is not passed at all */
    words = x64_rec(a->ty, sse);
    for (k = 0; k < words; k++) {
        gr += !sse[k];
        fr += sse[k];
    }
    if (words && *ngr + gr <= 6 && *nfr + fr <= 8) {
        for (k = 0; k < words; k++)
            args[nargs++] = x64_piece(a->v, size, k, sse[k]);
        *ngr += gr;
        *nfr += fr;
    } else {
        args[nargs++] = x64_byval(a->v, size, x64_stack_align(a->ty));
    }
    return nargs;
}

/* The parameter p of type pt, a record or a 128-bit integer, of the function being started. */
/* Is the doubleword at off of an object of type t a pointer? (A kernel's parameters come from the host, and
   the pointers among them, also those inside its structures, are to global memory.) */
static int ptr_word(Type *t, u64 off)
{
    Field *fl;
    if (t->kind == TY_PTR)
        return off == 0;
    if (t->kind == TY_ARRAY) {
        u64 es = type_size(t->base);
        return es && off < es * t->len ? ptr_word(t->base, off % es) : 0;
    }
    if (t->kind != TY_STRUCT)
        return 0;
    if (t->canon)
        t = t->canon;
    if (t->vkind)
        return 0;
    for (fl = t->fields; fl; fl = fl->next)
        if (!fl->bitwidth && off >= fl->off && off < fl->off + type_size(fl->ty))
            return ptr_word(fl->ty, off - fl->off);
    return 0;
}

static void x64_param(Sym *p, Type *pt)
{
    int sse[2], vm = vec_abi(pt);
    u64 size = type_size(pt), off;
    u32 words = x64_rec(pt, sse), k, gr = 0, fr = 0, v;
    if (vm && cur_named_fr < 8) {
        p->slot = ir_new_slot(F, size, (u32)size);
        ir_store(F, vm, ir_slot_addr(F, p->slot, 0), ir_add_param(F, vec_ity(vm)));
        cur_named_fr++;
        return;
    }
    if (type_is_128(pt)) {
        words = 2;
        sse[0] = sse[1] = 0;
    }
    for (k = 0; k < words; k++) {
        gr += !sse[k];
        fr += sse[k];
    }
    if (words && cur_named_gr + gr <= 6 && cur_named_fr + fr <= 8) {
        /* in registers: put together in a slot that holds all of every eightbyte */
        p->slot = ir_new_slot(F, 8 * words, type_align(pt) > 8 ? type_align(pt) : 8);
        for (k = 0; k < words; k++) {
            int it = !sse[k] ? IT_I64 : size - 8 * k >= 8 ? IT_F64 : IT_F32;
            v = ir_add_param(F, it);
            if (cur_fn_kernel && it == IT_I64 && type_is_record(pt) && ptr_word(pt, 8 * (u64)k) && F->ins[v].op == OP_PARAM)
                F->ins[v].mem = PARAM_GLOBAL;
            ir_store(F, it == IT_I64 ? M_64 : it == IT_F64 ? M_F64 : M_F32, ir_slot_addr(F, p->slot, 8 * k), v);
        }
        cur_named_gr += gr;
        cur_named_fr += fr;
        return;
    }
    if (cur_fn_kernel) {
        /* a kernel's: the doublewords of the block are parameters of their own, put together in a slot, so
           that the members can become values */
        u32 nw = (u32)((size + 7) / 8);
        p->slot = ir_new_slot(F, 8 * nw, type_align(pt) > 8 ? type_align(pt) : 8);
        for (k = 0; k < nw; k++) {
            v = ir_add_param(F, IT_I64);
            if (k)
                F->param_ty[F->nparams - 1] = 0x40;
            else
                F->param_ty[F->nparams - 1] |= 0x80 | (x64_stack_align(pt) > 8 ? 0x20 : 0);
            if (type_is_record(pt) && ptr_word(pt, 8 * (u64)k) && F->ins[v].op == OP_PARAM)
                F->ins[v].mem = PARAM_GLOBAL;
            ir_store(F, M_64, ir_slot_addr(F, p->slot, 8 * k), v);
        }
        return;
    }
    /* on the stack: the parameter is the block itself */
    v = ir_add_param(F, IT_I64);
    F->param_ty[F->nparams - 1] |= 0x80 | (x64_stack_align(pt) > 8 ? 0x20 : 0);
    /* (opt.c, roots_apart: the block is this function's own copy, which no other pointer reaches: the same as a
       restrict pointer to it. ufsm warp_w4_ref: the fields of its "sym sy" are read once, not again after each store
       of a byte) */
    if (!cur_fn_dev && opt_alias_roots() && F->ins[v].op == OP_PARAM)
        F->ins[v].flags = PARAM_PTR | PARAM_RESTRICT;
    for (off = 8; off < size; off += 8) {
        ir_add_param(F, IT_I64);
        F->param_ty[F->nparams - 1] = 0x40;
    }
    p->slot = ir_new_slot(F, 8, 8);
    p->byref = 1;
    ir_store(F, M_64, ir_slot_addr(F, p->slot, 0), v);
}

/* va_start(ap, ...): how far into the saved registers the unnamed arguments begin, where the ones on the
   stack are, and where the registers were saved. */
static void x64_va_start(Expr *ap)
{
    u32 gr = cur_named_gr > 6 ? 6 : cur_named_gr, fr = cur_named_fr > 8 ? 8 : cur_named_fr, k, p;
    rvalue(ap);
    p = ap->v;
    ir_store(F, M_32, p, ir_const(F, IT_I32, 8 * gr));
    {
        u32 sq39_ = ir_const(F, IT_I32, 48 + 16 * fr);
        u32 sq40_ = ir_ins(F, OP_ADD, IT_I64, p, ir_const(F, IT_I64, 4));
        ir_store(F, M_32, sq40_, sq39_);
    }
    for (k = 0; k < 2; k++) {
        u32 v = ir_raw(F, OP_VASTART, IT_I64, k, 0);
        if (F->cur)
            ir_append(F, F->cur, v);
        ir_store(F, M_64, ir_ins(F, OP_ADD, IT_I64, p, ir_const(F, IT_I64, 8 + 8 * k)), v);
    }
}

/* va_arg(ap, t): from the saved registers of its class (or classes) while they last, else from the stack. */
static void x64_va_arg(Expr *e, Expr *ap, Type *t)
{
    int sse[2], rec = type_is_record(t);
    u64 size = type_size(t);
    int va = vec_abi(t) == M_V128; /* one xmm register, saved whole */
    u32 words = va ? 1 : rec ? x64_rec(t, sse) : type_is_128(t) ? 2 : 1, gr = 0, fr = 0, k, p, a;
    u32 slot, gp_at, fp_at, stk_at, gp = 0, fp = 0, ok = 0, c;
    u32 reg, stk = 0, done = 0;
    u64 step = rec ? (size + 7) & ~(u64)7 : type_is_128(t) ? 16 : 8;
    rvalue(ap);
    p = ap->v;
    if (rec && !size) {
        set_expr(e, t, new_temp(t), 1);
        return;
    }
    if (!rec || va) {
        sse[0] = va || type_is_float(t);
        sse[1] = 0;
    }
    for (k = 0; k < words; k++) {
        gr += !sse[k];
        fr += sse[k];
    }
    slot = new_temp(type_ptr(ty_char));
    gp_at = p;
    fp_at = ir_ins(F, OP_ADD, IT_I64, p, ir_const(F, IT_I64, 4));
    stk_at = ir_ins(F, OP_ADD, IT_I64, p, ir_const(F, IT_I64, 8));
    if (words && F->cur) {
        u32 base, gpx, fpx;
        reg = ir_new_block(F);
        stk = ir_new_block(F);
        done = ir_new_block(F);
        if (gr) {
            gp = ir_load(F, IT_I32, M_32, gp_at);
            ok = ir_ins(F, OP_ULE, IT_I32, gp, ir_const(F, IT_I32, 48 - 8 * gr));
        }
        if (fr) {
            fp = ir_load(F, IT_I32, M_32, fp_at);
            c = ir_ins(F, OP_ULE, IT_I32, fp, ir_const(F, IT_I32, 176 - 16 * fr));
            ok = ok ? ir_ins(F, OP_AND, IT_I32, ok, c) : c;
        }
        ir_br(F, ok, reg, stk);
        F->cur = reg;
        base = ir_load(F, IT_I64, M_64, ir_ins(F, OP_ADD, IT_I64, p, ir_const(F, IT_I64, 16)));
        gpx = gr ? ir_ins(F, OP_ADD, IT_I64, base, ir_ins(F, OP_ZEXT32, IT_I64, gp, 0)) : 0;
        fpx = fr ? ir_ins(F, OP_ADD, IT_I64, base, ir_ins(F, OP_ZEXT32, IT_I64, fp, 0)) : 0;
        if (words == 1 || !fr) {
            a = gr ? gpx : fpx; /* it lies there as it is */
        } else {
            /* an eightbyte from each kind of register, or two xmm registers (saved 16 bytes apart) */
            u32 ng = 0, nf = 0;
            a = ir_slot_addr(F, ir_new_slot(F, 16, 16), 0);
            for (k = 0; k < words; k++) {
                u32 src = sse[k] ? ir_ins(F, OP_ADD, IT_I64, fpx, ir_const(F, IT_I64, 16 * nf++))
                                 : ir_ins(F, OP_ADD, IT_I64, gpx, ir_const(F, IT_I64, 8 * ng++));
                ir_store(F, M_64, ir_ins(F, OP_ADD, IT_I64, a, ir_const(F, IT_I64, 8 * k)), ir_load(F, IT_I64, M_64, src));
            }
        }
        if (gr)
            ir_store(F, M_32, gp_at, ir_ins(F, OP_ADD, IT_I32, gp, ir_const(F, IT_I32, 8 * gr)));
        if (fr)
            ir_store(F, M_32, fp_at, ir_ins(F, OP_ADD, IT_I32, fp, ir_const(F, IT_I32, 16 * fr)));
        ir_store(F, M_64, slot, a);
        ir_jmp(F, done);
        F->cur = stk;
    }
    if (F->cur) {
        a = ir_load(F, IT_I64, M_64, stk_at);
        if (x64_stack_align(t) > 8)
            {
                u32 sq41_ = ir_const(F, IT_I64, (u64)-16);
                u32 sq42_ = ir_ins(F, OP_ADD, IT_I64, a, ir_const(F, IT_I64, 15));
                a = ir_ins(F, OP_AND, IT_I64, sq42_, sq41_);
            }
        ir_store(F, M_64, stk_at, ir_ins(F, OP_ADD, IT_I64, a, ir_const(F, IT_I64, step)));
        ir_store(F, M_64, slot, a);
        if (done) {
            ir_jmp(F, done);
            F->cur = done;
        }
    }
    set_expr(e, t, ir_load(F, IT_I64, M_64, slot), 1);
}

/* IF_SSE0 and IF_SSE1 for a call that returns a record of type t in registers. */
static int x64_ret_flags(Type *t)
{
    int sse[2];
    if (opt_arch != ARCH_X64 || !x64_rec(t, sse))
        return 0;
    return (sse[0] ? IF_SSE0 : 0) | (sse[1] ? IF_SSE1 : 0);
}

/* ---- C++: calls ---- */

/* A lambda: its tokens, read again as code wherever it is called. Its captures are whatever
   was in scope where it was written, which is still in scope where it is called. */
typedef struct Lambda {
    Token *params; /* the parameter list, through its ')' */
    u32 nparams;
    Token *body;   /* from '{' through '}' */
    u32 nbody;
    u32 level;     /* the scope it was written in */
    Type *ret;     /* the declared result type, or 0 */
    int captures;
    Hide hide;     /* what could not be seen where it was written */
    Sym *fn;       /* as a function of its own, once it was converted to a pointer */
} Lambda;

#define LAM(t) ((t)->kind == TY_STRUCT ? (Lambda *)(t)->canon->lam : (Lambda *)0)

/* A body being read in place of a call to it: where its returns go. */
static struct Inl {
    int on;
    u32 end;    /* the block after the body */
    Type *ty;   /* the result type, once known */
    u32 slot;   /* 1 + the slot results are stored in */
    u32 start;  /* the block the body began in */
    u32 nret;
    int direct; /* the one return was reached unconditionally: its value is the result as it stands */
    u32 ret_cur;
    int cx;     /* evaluating a constexpr function: branches on constants are followed, not compiled */
    Expr val;
} inl;

static int inl_on(void)
{
    return inl.on;
}

static Sym *cv_lvalue; /* the constant whose address the expression being read takes */
static Expr *call_pre; /* arguments read before the function was known, for the next call() */
static u32 call_npre;
static Sym *call_sym;  /* the function the next call() calls, when it is known by name */

/* Collects the tokens from the current one, an opening bracket, through the one that closes it. */
static Token *grab_balanced(u32 *np)
{
    Token *buf = 0, *out;
    u32 n = 0, cap = 0, depth = 0;
    for (;;) {
        int k = tok.kind;
        if (k == T_EOF)
            error_at(tok.loc, "unexpected end of file");
        if (n == cap) {
            cap = cap ? cap * 2 : 64;
            buf = (Token *)xrealloc(buf, cap * sizeof(Token));
        }
        buf[n++] = tok;
        if (k == T_LPAREN || k == T_LBRACK || k == T_LBRACE)
            depth++;
        else if ((k == T_RPAREN || k == T_RBRACK || k == T_RBRACE) && --depth == 0)
            break;
        next();
    }
    next();
    out = (Token *)arena_alloc(&A, n * sizeof(Token));
    memcpy(out, buf, n * sizeof(Token));
    free(buf);
    *np = n;
    return out;
}

/* Makes *a the address of an object of type bt that a reference can be bound to: the
   object itself if *a is one, else a temporary holding its value. */
static void ref_addr(Expr *a, Type *bt)
{
    Expr lv;
    u32 slot;
    if (a->lval && !a->bitwidth) {
        if (type_is_record(a->ty) ? type_is_record(bt) && a->ty->canon == bt->canon
                                  : a->ty->kind == TY_ARRAY || a->ty->kind == TY_FUNC ||
                                        type_compatible(unqual(bt), unqual(a->ty)))
            return;
    }
    rvalue(a);
    slot = ir_new_slot(F, type_size(bt), type_align(bt));
    set_expr(&lv, unqual(bt), ir_slot_addr(F, slot, 0), 1);
    assign(&lv, a);
    set_expr(a, bt, ir_slot_addr(F, slot, 0), 1);
}

/* Reads the arguments of a call, the '(' already read, through the ')'; they are left as written. */
static u32 parse_args(Expr *av, u32 max)
{
    u32 n = 0;
    int saved_stop = launch_stop;
    launch_stop = 0;
    while (tok.kind != T_RPAREN) {
        if (n == max)
            error_at(tok.loc, "too many arguments");
        assign_expr(&av[n++]);
        if (!accept(T_COMMA))
            break;
    }
    expect(T_RPAREN);
    launch_stop = saved_stop;
    return n;
}

/* How far an argument is from a parameter's type: 0 the same, more for each kind of conversion, -1 impossible. */
static int conv_cost(Expr *a, Type *pt)
{
    Type *at = a->ty;
    int ref = 0;
    if (pt->kind == TY_REF) {
        pt = pt->base;
        if (!a->lval && !(pt->quals & Q_CONST))
            return -1; /* a temporary binds to a const reference only */
        ref = 1;
        if (pt->kind == TY_ARRAY) {
            /* a reference to an array: the lengths must agree, then as for the elements' addresses */
            if (at->kind != TY_ARRAY || at->len != pt->len)
                return -1;
            pt = type_ptr(pt->base);
        }
    }
    if (at->kind == TY_ARRAY)
        at = type_ptr(at->base);
    else if (at->kind == TY_FUNC)
        at = type_ptr(at);
    at = unqual(at);
    pt = unqual(pt);
    if (pt->kind == TY_TPARAM)
        return 0;
    if (type_is_record(pt) || type_is_record(at)) {
        if (LAM(at) && pt->kind == TY_PTR && pt->base->kind == TY_FUNC)
            return 1;
        return type_is_record(pt) && type_is_record(at) && pt->canon == at->canon ? 0 : -1;
    }
    if (pt->kind == TY_PTR) {
        if (at->kind == TY_PTR) {
            if (type_compatible(pt, at))
                return 0;
            if (type_compatible(unqual(pt->base), unqual(at->base)))
                return (at->base->quals & ~pt->base->quals & ~Q_PUN) ? -1 : 1;
            if (pt->base->kind == TY_VOID)
                return 2;
            if (at->base->kind == TY_VOID)
                return 4; /* as in C; nullptr comes this way too */
            return -1;
        }
        if (type_is_int(at) && a->konst)
            return 3; /* a null pointer constant, presumably */
        return -1;
    }
    if (at->kind == TY_PTR)
        return pt->kind == TY_BOOL ? 4 : -1;
    if (!type_is_arith(pt) || !type_is_arith(at))
        return -1;
    if (ref && pt->kind != at->kind)
        return 5;
    if (pt->kind == at->kind)
        return 0;
    if (type_is_int(pt) && type_is_int(at))
        return pt->kind == TY_INT && type_size(at) < 4 ? 1 : 2;
    if (type_is_float(pt) && type_is_float(at))
        return pt->kind == TY_DOUBLE && at->kind == TY_FLOAT ? 1 : 2;
    return 3;
}

static Sym *tmpl_candidate(Sym *ts, TArgs *given, Expr *av, u32 n);

/* Picks the function of a set that the arguments fit best. given: template arguments written out, or 0. */
static Sym *overload_pick(Sym *set, TArgs *given, Expr *av, u32 n, u32 loc)
{
    Sym *s, *best = 0, *c;
    int best_cost = 0, best_t = 0;
    for (s = set; s; s = s->over) {
        int cost = 0, is_t = s->kind == SK_TEMPLATE;
        u32 k;
        Type *ft;
        c = s;
        if (is_t) {
            c = tmpl_candidate(s, given, av, n);
            if (!c)
                continue;
        } else if (given) {
            continue;
        }
        ft = c->ty;
        if (ft->kind != TY_FUNC)
            continue;
        if (n > ft->nparams && !ft->variadic && !ft->oldstyle)
            continue;
        for (k = n; k < ft->nparams && !ft->oldstyle; k++)
            if (!c->pdef || !c->pdef[k])
                break;
        if (k < ft->nparams && !ft->oldstyle)
            continue; /* too few arguments */
        for (k = 0; k < n && k < ft->nparams && cost >= 0; k++) {
            int cc = conv_cost(&av[k], ft->params[k]);
            cost = cc < 0 ? -1 : cost + cc;
        }
        if (cost < 0)
            continue;
        if (n > ft->nparams)
            cost += 10; /* through the "..." */
        if (!best || cost < best_cost || (cost == best_cost && best_t && !is_t)) {
            best = c;
            best_cost = cost;
            best_t = is_t;
        }
    }
    if (!best)
        error_at(loc, "no function '%s' takes these arguments", intern_str(set->name));
    return best;
}

/* A C library math function whose result depends on its arguments alone: only errno is written, and not under
   -fno-math-errno (these never set it). Two calls with the same arguments give the same value (clang: readnone). */
static int pure_math_in(const char *n)
{
    static const char *const always[] = {"fabs", "floor", "ceil", "trunc", "round", "rint", "nearbyint", "copysign", "fmin", "fmax", 0};

    static const char *const noerrno[] = {"sin", "cos", "tan", "asin", "acos", "atan", "atan2", "sinh", "cosh", "tanh", "asinh",
                                          "acosh", "atanh", "exp", "exp2", "expm1", "log", "log2", "log10", "log1p", "pow",
                                          "sqrt", "cbrt", "hypot", "erf", "erfc", "fmod", "remainder", 0};
    int k;
    if (F && !(F->fp & FP_RN) && (strcmp(n, "rint") == 0 || strcmp(n, "nearbyint") == 0))
        return 0; /* FENV_ACCESS: these two read the rounding mode, which a call between two of them may have changed */
    for (k = 0; always[k]; k++)
        if (strcmp(n, always[k]) == 0)
            return 1;
    if (opt_math_errno)
        return 0;
    for (k = 0; noerrno[k]; k++)
        if (strcmp(n, noerrno[k]) == 0)
            return 1;
    return 0;
}

static int pure_math(const char *n)
{
    char base[16];
    size_t len = strlen(n);
    if (pure_math_in(n))
        return 1;
    if (len < 2 || len >= sizeof base || (n[len - 1] != 'f' && n[len - 1] != 'l'))
        return 0;
    memcpy(base, n, len - 1); /* sinf, sinl: sin */
    base[len - 1] = 0;
    return pure_math_in(base);
}

/* ---- [[mcc::static]]: a function made anew for each value of its first parameter ----
   The definition is kept as its tokens. A call or launch names the value: a constant (a constexpr object, the
   result of a constexpr call, an element of a constant table at a constant index), or an element of a constant
   table at an index of the run. For each different value the body is read once more, as an ordinary function
   without that parameter, in which the parameter's name is a constexpr object of the value: every read of it
   is a number in the parser (array sizes, static_assert, case, unroll counts). An instance is named after the
   function, "$S" and the 64-bit FNV-1a hash of the value's members; equal values share one. With an index of
   the run there is an instance for every row of the table, and the site takes its function (a kernel: its name)
   from a table beside it. */
typedef struct MsInst {
    u8 *key;     /* the bytes of the value's members in the order they are declared (no padding) */
    u32 nkey;
    u64 hash;
    Sym *fn;
    u32 val;     /* the constexpr object with the value */
    Buf rows;    /* --static-map: the table rows that have this value */
    u32 fact[7]; /* a kernel: what every launch of the instance has in common, as struct Launch's kv and kmask: the */
    u8 fact_mask, launched; /* numbers that are the same constant at each of its launch sites (the PTX back end's) */
    struct MsInst *next;
} MsInst;

typedef struct Ms {
    Sym *s;
    Type *ty;    /* the function's type as it is written */
    Token *body;
    u32 nbody;
    u32 loc;
    MsInst *insts;
    u32 ninsts;
    struct Ms *next;
} Ms;

static Ms *ms_all;
static MsInst *ms_cur; /* the instance whose body is being read */
static int param_mstatic; /* the parameter list just read has a [[mcc::static]] parameter */
int opt_static_map;
static void ms_pend(Ms *m, MsInst *in);
static void lazy_facts(u32 sym, const u32 *v, u8 mask);

/* The instance in is launched at a site with these constants (lc 0: called, not launched). */
static void ms_site(MsInst *in, const struct Launch *lc)
{
    u8 m;
    int k;
    if (!lc || !lc->on)
        return;
    m = lc->kmask;
    if (in->launched) {
        m &= in->fact_mask;
        for (k = 0; k < 7; k++)
            if (((m >> k) & 1) && in->fact[k] != lc->kv[k])
                m &= (u8)~(1 << k);
    } else {
        memcpy(in->fact, lc->kv, sizeof in->fact);
    }
    in->launched = 1;
    in->fact_mask = m;
    lazy_facts(sym_obj(in->fn), in->fact, m);
}

static int tok_same(const Token *a, const Token *b)
{
    if (a->kind != b->kind || a->v != b->v)
        return 0;
    return a->kind == T_IDENT || a->p == b->p || (a->p && b->p && memcmp(a->p, b->p, a->v) == 0);
}

/* The n tokens t of one launch number with the instance's value put for the argument (the tokens at, nat, as the
   call has them: "CONV[j]"), read with nothing placed: 1 and *out if that is a constant. */
static int ms_number(MsInst *in, Ms *m, const Token *t, u32 n, const Token *at, u32 nat, Type *to, u64 *out)
{
    static u32 vname;
    Token *b;
    u32 k, nb = 0, hit = 0, saved = F->cur;
    int saved_stop = launch_stop, ok;
    Expr x;
    Sym *v;
    if (!n || !nat)
        return 0;
    if (!vname)
        vname = intern("__mcc_static_value", 18);
    b = (Token *)xmalloc((n + 1) * sizeof(Token));
    for (k = 0; k < n;) {
        u32 j = 0;
        while (k + nat <= n && j < nat && tok_same(&t[k + j], &at[j]))
            j++;
        if (j == nat) {
            b[nb] = t[k];
            b[nb].kind = T_IDENT;
            b[nb++].v = vname;
            k += nat;
            hit = 1;
        } else {
            b[nb++] = t[k++];
        }
    }
    if (!hit) {
        free(b);
        return 0; /* (it does not name the value: what it is was seen where it was first read) */
    }
    b[nb] = t[n - 1];
    b[nb++].kind = T_SEMI;
    push_scope();
    v = new_sym(vname, SK_VAR, type_qual(m->ty->params[0], Q_CONST));
    v->is_static = 1;
    v->defined = 1;
    v->objsym = in->val;
    bind(v);
    F->cur = 0;
    launch_stop = 0;
    replay(b, nb);
    assign_expr(&x);
    rvalue(&x);
    if (tok.kind != T_SEMI)
        error_at(tok.loc, "a launch parameter of '%s' cannot be read with the value of its [[mcc::static]] parameter", intern_str(m->s->name));
    next();
    ok = !type_is_record(x.ty) && type_is_scalar(x.ty);
    if (ok) {
        convert(&x, to);
        ok = ir_is_const(F, x.v, out);
    }
    dead_close();
    F->cur = saved;
    launch_stop = saved_stop;
    pop_scope();
    free(b);
    return ok;
}

/* The launch lc of the instance in, whose argument is written with the tokens at: what of its seven numbers is a
   constant once the instance's value stands for the argument ("CONV[j].nbo", "CONV[j].nch > 1 ? a : b" with j of
   the run: constants of the row). A grid or block written dim3(x, y, z) is read number by number. */
static void ms_subst(MsInst *in, Ms *m, struct Launch *lc, const Token *at, u32 nat)
{
    static u32 dim3;
    u32 e;
    u64 c;
    if (!lc->on || !nat)
        return;
    if (!dim3)
        dim3 = intern("dim3", 4);
    for (e = 0; e < 2; e++) {
        const Token *t = lc->xt[e];
        u32 n = lc->xn[e], j, depth = 0, from = 2, x = 0;
        if (n >= 3 && t[0].kind == T_IDENT && t[0].v == dim3 && t[1].kind == T_LPAREN && t[n - 1].kind == T_RPAREN) {
            for (j = 2; j < n; j++) {
                int kd = t[j].kind;
                if ((kd == T_COMMA && !depth) || j == n - 1) {
                    if (depth)
                        break; /* (not one dim3(...): "dim3(a).x + f(b)") */
                    if (x < 3 && !((lc->kmask >> (3 * e + x)) & 1) && ms_number(in, m, t + from, j - from, at, nat, ty_uint, &c)) {
                        lc->kv[3 * e + x] = (u32)c;
                        lc->kmask |= (u8)(1 << (3 * e + x));
                    }
                    x++;
                    from = j + 1;
                } else if (kd == T_LPAREN || kd == T_LBRACK || kd == T_LBRACE) {
                    depth++;
                } else if ((kd == T_RPAREN || kd == T_RBRACK || kd == T_RBRACE) && depth) {
                    depth--;
                }
            }
            if (j == n)
                for (; x && x < 3; x++) {
                    lc->kv[3 * e + x] = 1; /* dim3(a) is (a, 1, 1) */
                    lc->kmask |= (u8)(1 << (3 * e + x));
                }
        } else if (!((lc->kmask >> (3 * e)) & 1) && ((lc->kmask >> (3 * e + 1)) & 1) && ms_number(in, m, t, n, at, nat, ty_uint, &c)) {
            /* (an integer: y and z are 1 already) */
            lc->kv[3 * e] = (u32)c;
            lc->kmask |= (u8)(1 << (3 * e));
        }
    }
    if (!(lc->kmask & 64) && lc->xn[2] && ms_number(in, m, lc->xt[2], lc->xn[2], at, nat, ty_ulong, &c) && c <= 0xffffffffUL) {
        lc->kv[6] = (u32)c;
        lc->kmask |= 64;
    }
}

static const Token *ms_at; /* the tokens of the [[mcc::static]] argument of the call being read (0: not kept) */
static u32 ms_nat;

/* ms_site with the launch as it is for this instance */
static void ms_launched(Ms *m, MsInst *in, const struct Launch *lc)
{
    struct Launch l;
    if (!lc || !lc->on)
        return;
    l = *lc;
    if (ms_at)
        ms_subst(in, m, &l, ms_at, ms_nat);
    ms_site(in, &l);
}

/* The members of an object of type t at off, in the order they are declared: their bytes go to key (if it is
   one) from the object at p; 0 if the type has something a static parameter cannot be (a pointer). */
static int ms_walk(Type *t, u64 off, const u8 *p, Buf *key)
{
    Field *fl;
    u64 k;
    if (t->kind == TY_PTR || t->kind == TY_REF || t->kind == TY_FUNC || !type_complete(t))
        return 0;
    if (type_is_record(t) && !VK(t)) {
        Type *c = t->canon ? t->canon : t;
        if (t->kind == TY_UNION) {
            if (key)
                buf_put(key, p + off, (size_t)type_size(t)); /* (a union: all of it) */
            for (fl = c->fields; fl; fl = fl->next)
                if (!ms_walk(fl->ty, off + fl->off, p, 0))
                    return 0;
            return 1;
        }
        for (fl = c->fields; fl; fl = fl->next) {
            if (fl->bitwidth) {
                u64 v = 0, b0 = fl->bitoff / 8, nb = (fl->bitoff % 8 + fl->bitwidth + 7) / 8;
                u8 out[8];
                if (!key)
                    continue;
                for (k = 0; k < nb && k < 8; k++)
                    v |= (u64)p[off + fl->off + b0 + k] << (8 * k);
                v = (v >> (fl->bitoff % 8)) & (fl->bitwidth >= 64 ? ~(u64)0 : ((u64)1 << fl->bitwidth) - 1);
                for (k = 0; k < 8; k++)
                    out[k] = (u8)(v >> (8 * k));
                buf_put(key, out, (size_t)((fl->bitwidth + 7) / 8));
                continue;
            }
            if (!ms_walk(fl->ty, off + fl->off, p, key))
                return 0;
        }
        return 1;
    }
    if (t->kind == TY_ARRAY) {
        for (k = 0; k < t->len; k++)
            if (!ms_walk(t->base, off + k * type_size(t->base), p, key))
                return 0;
        return 1;
    }
    if (key)
        buf_put(key, p + off, (size_t)type_size(t));
    return 1;
}

/* the value at p as a C initializer, for messages and --static-map */
static void ms_text(Type *t, u64 off, const u8 *p, Buf *b)
{
    Field *fl;
    u64 k, v = 0;
    char tmp[64];
    if (type_is_record(t) && !VK(t)) {
        Type *c = t->canon ? t->canon : t;
        int first = 1;
        buf_put(b, "{", 1);
        for (fl = c->fields; fl; fl = fl->next) {
            if (!fl->name && !type_is_record(fl->ty))
                continue;
            if (!first)
                buf_put(b, ", ", 2);
            first = 0;
            if (fl->name) {
                buf_put(b, ".", 1);
                buf_put(b, intern_str(fl->name), strlen(intern_str(fl->name)));
                buf_put(b, " = ", 3);
            }
            if (fl->bitwidth) {
                u64 b0 = fl->bitoff / 8, nb = (fl->bitoff % 8 + fl->bitwidth + 7) / 8;
                for (v = 0, k = 0; k < nb && k < 8; k++)
                    v |= (u64)p[off + fl->off + b0 + k] << (8 * k);
                v = (v >> (fl->bitoff % 8)) & (fl->bitwidth >= 64 ? ~(u64)0 : ((u64)1 << fl->bitwidth) - 1);
                sprintf(tmp, "%lu", (unsigned long)v);
                buf_put(b, tmp, strlen(tmp));
            } else {
                ms_text(fl->ty, off + fl->off, p, b);
            }
            if (t->kind == TY_UNION)
                break;
        }
        buf_put(b, "}", 1);
        return;
    }
    if (t->kind == TY_ARRAY) {
        buf_put(b, "{", 1);
        for (k = 0; k < t->len; k++) {
            if (k)
                buf_put(b, ", ", 2);
            ms_text(t->base, off + k * type_size(t->base), p, b);
        }
        buf_put(b, "}", 1);
        return;
    }
    for (k = 0; k < type_size(t) && k < 8; k++)
        v |= (u64)p[off + k] << (8 * k);
    if (t->kind == TY_BOOL)
        sprintf(tmp, "%s", v ? "true" : "false");
    else if (type_is_float(t))
        sprintf(tmp, type_size(t) == 4 ? "0x%lxf (the bits)" : "0x%lx (the bits)", (unsigned long)v);
    else if (type_is_unsigned(t) || type_size(t) > 8)
        sprintf(tmp, "%lu", (unsigned long)v);
    else {
        u32 w = (u32)type_size(t) * 8;
        if (w < 64 && ((v >> (w - 1)) & 1))
            v |= ~(u64)0 << w;
        sprintf(tmp, "%ld", (long)(i64)v);
    }
    buf_put(b, tmp, strlen(tmp));
}

static Ms *ms_of(u32 objsym)
{
    Ms *m;
    for (m = ms_all; m; m = m->next)
        if (m->s->objsym == objsym)
            return m;
    return 0;
}

/* The instance of m for the value in the object at p (of the parameter's type); made if it is new. */
static MsInst *ms_instance(Ms *m, const u8 *p, u32 loc)
{
    Type *pt = m->ty->params[0], *fty;
    Buf key;
    MsInst *in;
    u64 h = ((u64)0xcbf29ce4 << 32) | 0x84222325, size = type_size(pt), off;
    u32 k, os;
    char name[40];
    const char *base;
    Sym *fn;
    Buf nb, canon;
    memset(&key, 0, sizeof key);
    ms_walk(pt, 0, p, &key);
    for (in = m->insts; in; in = in->next)
        if (in->nkey == key.len && memcmp(in->key, key.p, key.len) == 0) {
            free(key.p);
            return in;
        }
    for (k = 0; k < key.len; k++) {
        h ^= key.p[k];
        h *= ((u64)0x100 << 32) | 0x1b3;
    }
    for (in = m->insts; in; in = in->next)
        if (in->hash == h)
            error_at(loc, "two values of the [[mcc::static]] parameter of '%s' have the same name (hash %08lx%08lx)", intern_str(m->s->name),
                     (unsigned long)(h >> 32), (unsigned long)(h & 0xffffffffUL));
    in = (MsInst *)arena_alloc(&A, sizeof(MsInst));
    memset(in, 0, sizeof *in);
    in->key = (u8 *)arena_alloc(&A, key.len ? key.len : 1);
    memcpy(in->key, key.p, key.len);
    in->nkey = (u32)key.len;
    in->hash = h;
    free(key.p);
    /* the value as an object (what lies between the members is whatever the first value seen had there: nothing
       reads it) */
    memset(&canon, 0, sizeof canon);
    buf_put(&canon, p, (size_t)size);
    off = obj_reserve(O, SEC_CONST, size, type_align(pt));
    buf_put(&O->sec[SEC_CONST], canon.p, (size_t)size);
    free(canon.p);
    os = obj_add_sym(O, 0, SEC_CONST, off, 0);
    O->syms[os].size = O->syms[os].dsize = size;
    O->syms[os].kind = 2;
    cx_mark(os);
    in->val = os;
    /* the function: the one written, without its first parameter, under the instance's name */
    fn = (Sym *)arena_alloc(&A, sizeof(Sym));
    *fn = *m->s;
    fty = type_func(m->ty->base, m->ty->params + 1, m->ty->pnames ? m->ty->pnames + 1 : 0, m->ty->nparams - 1, m->ty->variadic, 0);
    fn->ty = fty;
    sprintf(name, "$S%08lx%08lx", (unsigned long)(h >> 32), (unsigned long)(h & 0xffffffffUL));
    memset(&nb, 0, sizeof nb);
    base = intern_str(m->s->name);
    buf_put(&nb, base, strlen(base));
    buf_put(&nb, name, strlen(name));
    fn->name = intern((const char *)nb.p, nb.len);
    nb.len = 0;
    base = intern_str(m->s->asmname ? m->s->asmname : m->s->name);
    buf_put(&nb, base, strlen(base));
    buf_put(&nb, name, strlen(name));
    fn->asmname = intern((const char *)nb.p, nb.len);
    free(nb.p);
    fn->objsym = NOSYM;
    fn->defined = 0;
    fn->ms = 0;
    fn->shadow = fn->scope_next = fn->real = fn->tent_next = fn->over = fn->cs_next = 0;
    fn->pdef = 0;
    fn->npdef = 0;
    in->fn = fn;
    in->next = m->insts;
    m->insts = in;
    if (++m->ninsts == 257)
        warn_at(loc, "more than 256 instances of '%s' (one for each value of its [[mcc::static]] parameter)", intern_str(m->s->name));
    ms_pend(m, in);
    return in;
}

/* The base of the address v: the object symbol it is an offset from (constant: *off, *rest 0; else *rest 1), or
   NOSYM. */
static u32 ms_base(u32 v, i64 *off, int *rest)
{
    *off = 0;
    *rest = 0;
    for (;;) {
        Ins *i = &F->ins[v];
        u64 c;
        if (i->op == OP_ADDR) {
            *off += (i64)(i32)i->b;
            return i->a;
        }
        if (i->op != OP_ADD)
            return NOSYM;
        if (ir_is_const(F, i->b, &c)) {
            *off += (i64)c;
            v = i->a;
        } else if (F->ins[i->a].op == OP_ADDR || F->ins[i->a].op == OP_ADD) {
            *rest = 1;
            v = i->a;
        } else if (F->ins[i->b].op == OP_ADDR || F->ins[i->b].op == OP_ADD) {
            *rest = 1;
            v = i->b;
        } else {
            return NOSYM;
        }
    }
}

/* The argument *a for the static parameter of m at a call or launch. A constant value: returns its instance
   (*idx 0). An element of a constant table at an index of the run: an instance for every row; returns 0, *tab is
   a new table of the rows' functions (kernels: of their names) and *idx the index as a value. */
static MsInst *ms_arg(Ms *m, Expr *a, u32 loc, u32 *tab, u32 *idx, const struct Launch *lc)
{
    Type *pt = m->ty->params[0];
    u64 size = type_size(pt), n, k;
    i64 off = 0;
    int rest = 0;
    u32 base = NOSYM;
    const ObjSym *os;
    *tab = 0;
    *idx = 0;
    if (type_is_record(pt) != type_is_record(a->ty) || (type_is_record(pt) && (pt->canon ? pt->canon : pt) != (a->ty->canon ? a->ty->canon : a->ty)))
        error_at(loc, "the argument of the [[mcc::static]] parameter of '%s' has another type", intern_str(m->s->name));
    if (a->lval || type_is_record(a->ty))
        base = ms_base(a->v, &off, &rest);
    os = base != NOSYM ? &O->syms[base] : 0;
    if (os && !(os->sec == SEC_CONST && os->kind != 1 && (os->size ? os->size : os->dsize) >= size &&
                os->value + (os->size ? os->size : os->dsize) <= O->sec[SEC_CONST].len && !a->bitwidth))
        os = 0;
    if (os && !rest) {
        if (off < 0 || (u64)off + size > (os->size ? os->size : os->dsize))
            error_at(loc, "the argument of the [[mcc::static]] parameter of '%s' is outside its table", intern_str(m->s->name));
        return ms_instance(m, O->sec[SEC_CONST].p + os->value + off, loc);
    }
    if (os && rest && !type_is_record(pt) && type_size(a->ty) != size)
        os = 0;
    if (os && rest && off == 0) {
        /* T[i]: an instance for every row, and the table of them */
        u64 tsize = os->size ? os->size : os->dsize, toff;
        u32 ts, bsym = base;
        n = tsize / size;
        toff = obj_reserve(O, opt_target == TARGET_LINUX ? SEC_DATA : SEC_DATA, 8 * n, 8);
        for (k = 0; k < 8 * n; k++)
            buf_put(&O->sec[SEC_DATA], "", 1);
        ts = obj_add_sym(O, 0, SEC_DATA, toff, 0);
        O->syms[ts].size = O->syms[ts].dsize = 8 * n;
        O->syms[ts].kind = 2;
        for (k = 0; k < n; k++) {
            MsInst *in = ms_instance(m, O->sec[SEC_CONST].p + O->syms[bsym].value + k * size, loc);
            char row[80];
            u32 target;
            sprintf(row, " %.40s[%lu]", O->syms[bsym].name ? intern_str(O->syms[bsym].name) : "(table)", (unsigned long)k);
            buf_put(&in->rows, row, strlen(row));
            ms_launched(m, in, lc);
            if (lc && lc->on) {
                const char *kn = intern_str(in->fn->asmname);
                target = string_sym((const u8 *)kn, strlen(kn) + 1);
            } else {
                target = sym_obj(in->fn);
            }
            obj_add_reloc(O, SEC_DATA, (u32)(toff + 8 * k), R_ABS64, target, 0);
        }
        *tab = ts;
        *idx = ir_ins(F, OP_UDIV, IT_I64, ir_ins(F, OP_SUB, IT_I64, a->v, ir_addr(F, bsym, 0)), ir_const(F, IT_I64, size));
        return 0;
    }
    if (!type_is_record(pt)) {
        /* a number: a constant expression */
        Expr x = *a;
        u64 v;
        u8 bytes[8];
        rvalue(&x);
        convert(&x, pt);
        if (F->ins[x.v].op == OP_CONST || F->ins[x.v].op == OP_FCONST) {
            v = (u64)F->ins[x.v].a | ((u64)F->ins[x.v].b << 32);
            for (k = 0; k < 8; k++)
                bytes[k] = (u8)(v >> (8 * k));
            if (pt->kind == TY_BOOL)
                bytes[0] = v != 0;
            return ms_instance(m, bytes, loc);
        }
    }
    error_at(loc, "argument of [[mcc::static]] parameter '%s' of '%s' is neither a constant expression nor an element of a constexpr array",
             m->ty->pnames && m->ty->pnames[0] ? intern_str(m->ty->pnames[0]) : "(unnamed)", intern_str(m->s->name));
    return 0;
}

/* --static-map: every instance of the unit: its name, its value, the table rows that have the value */
static void ms_map(void)
{
    Ms *m;
    MsInst *in;
    for (m = ms_all; m; m = m->next)
        for (in = m->insts; in; in = in->next) {
            Buf b;
            memset(&b, 0, sizeof b);
            ms_text(m->ty->params[0], 0, O->sec[SEC_CONST].p + O->syms[in->val].value, &b);
            buf_put(&b, "", 1);
            printf("%s\t%s\t%.*s", intern_str(in->fn->asmname), (const char *)b.p, (int)in->rows.len, in->rows.len ? (const char *)in->rows.p : "");
            if (in->launched) {
                /* what every launch of it has in common: grid x y z, block x y z, shared bytes; ? where they differ or are not constants */
                static const char *const nm[7] = {"\tgrid ", ",", ",", " block ", ",", ",", " shared "};
                int k;
                for (k = 0; k < 7; k++) {
                    if ((in->fact_mask >> k) & 1)
                        printf("%s%lu", nm[k], (unsigned long)in->fact[k]);
                    else
                        printf("%s?", nm[k]);
                }
            }
            printf("\n");
            free(b.p);
        }
    ms_all = 0;
}

/* The definition of s, a function whose first parameter is [[mcc::static]]: kept, not compiled. The token is its '{'. */
static void ms_define(Sym *s, Type *ty, u32 loc)
{
    Ms *m = s->ms;
    Type *pt;
    u32 os;
    if (m && m->body)
        error_at(loc, "redefinition of '%s'", intern_str(s->name));
    if (ty->nparams < 1 || ty->oldstyle)
        error_at(loc, "[[mcc::static]] is for the first parameter of a function");
    pt = ty->params[0];
    if (!ms_walk(pt, 0, 0, 0) || !type_size(pt) || type_size(pt) > ((u64)1 << 20))
        error_at(loc, "the [[mcc::static]] parameter of '%s' must be a number, or a structure or array of numbers, passed by value (no pointers)",
                 intern_str(s->name));
    if (!m) {
        m = (Ms *)arena_alloc(&A, sizeof(Ms));
        memset(m, 0, sizeof *m);
        m->next = ms_all;
        ms_all = m;
    }
    m->s = s;
    m->ty = ty;
    m->loc = loc;
    s->ms = m;
    s->is_static = 1;
    if (tok.kind != T_LBRACE) {
        /* only declared (so far): a call needs the definition before it */
        os = sym_obj(s);
        O->syms[os].global = 0;
        return;
    }
    m->body = grab_balanced(&m->nbody);
    s->defined = 1;
    /* (the function as written has no code: a use of its name that is not a call or launch has nothing to refer to) */
    os = sym_obj(s);
    O->syms[os].global = 0;
}

static void call(Expr *e);

/* A call of the constexpr function *e (the token after its '(' is the current one). The arguments are read once with
   nothing placed and the call is handed to cx.c. 1: it is a constant, and *e is that: a number, or the address of a
   new read-only object with the bytes of the structure (whose members are constants in turn). 0: it is not, and the
   tokens are back for it to be read as the call it is; where C wants a constant that is an error, with the reason. */
static int cx_call(Expr *e, u32 loc, Expr *pre, u32 npre, Sym *csym)
{
    Token *buf = 0, *ct = 0;
    u32 n = 0, cap = 0, depth = 0, saved = F->cur, wloc = 0, sym = F->ins[e->v].a, nins0 = F->nins, nslots0 = F->nslots;
    Type *ret = e->ty->base->base;
    Expr r = *e;
    u64 val = 0;
    u8 *bytes = 0;
    const char *why = "";
    /* (C++: an initializer at file scope that is not constant is run when the program starts) */
    /* (and not where the call is never evaluated: the other arm of "1 ? 3 : f(0)", the right of "0 && f(0)", whose
       code is not placed. There a call that is not a constant is no error; it stays the call it is, in dead code) */
    int ok, need = !cx_quiet && !cx_dead && (cx_required || cx_init_name || (F == const_func && !opt_cxx));
    if (!pre) {
        for (;;) {
            int k = tok.kind;
            if (k == T_EOF)
                error_at(loc, "unexpected end of file in the arguments of a call");
            if (n == cap) {
                cap = cap ? cap * 2 : 32;
                buf = (Token *)xrealloc(buf, cap * sizeof(Token));
            }
            buf[n++] = tok;
            if (k == T_LPAREN || k == T_LBRACK || k == T_LBRACE)
                depth++;
            else if (k == T_RPAREN || k == T_RBRACK || k == T_RBRACE) {
                if (!depth)
                    break; /* the call's own ')' */
                depth--;
            }
            next();
        }
        next();
        ct = (Token *)arena_alloc(&A, n * sizeof(Token));
        memcpy(ct, buf, n * sizeof(Token));
        free(buf);
        replay(ct, n);
    } else {
        /* (C++: the arguments were read to choose the function; they are used again as they are) */
        call_pre = pre;
        call_npre = npre;
    }
    call_sym = csym;
    F->cur = 0;
    cx_branch(0, 0, 0, 0, 0, 0);
    cx_pass = 1;
    cx_last_call = 0;
    call(&r);
    cx_pass = 0;
    dead_close();
    F->cur = saved;
    ok = cx_last_call && F->ins[cx_last_call].op == OP_CALL &&
         cx_eval(F, nins0, nslots0, cx_last_call, type_is_record(ret) && type_complete(ret) ? type_size(ret) : 0, &val, &bytes, &why, &wloc);
    if (!ok) {
        if (need)
            error_note(loc, wloc, why[0] ? why : "its arguments are not constant expressions", "call of '%s' is not a constant expression",
                       cx_sym_name(sym));
        if (ct)
            replay(ct, n);
        return 0;
    }
    if (type_is_record(ret)) {
        u64 size = type_size(ret), off;
        u32 os;
        for (off = 0; bytes && off + 8 <= size; off += 8)
            if (ptr_word(ret, off) && memcmp(bytes + off, "\0\0\0\0\0\0\0\0", 8) != 0)
                why = "an address in its result (a result holds numbers; only the null pointer is one)";
        if (size > ((u64)1 << 20))
            why = "a result of more than 1 MiB";
        if (!bytes)
            why = "its result could not be read";
        if (why[0]) {
            free(bytes);
            if (need)
                error_note(loc, 0, why, "call of '%s' is not a constant expression", cx_sym_name(sym));
            if (ct)
                replay(ct, n);
            return 0;
        }
        off = obj_reserve(O, SEC_CONST, size, type_align(ret) < 8 && size >= 8 ? 8 : type_align(ret));
        buf_put(&O->sec[SEC_CONST], bytes, (size_t)size);
        free(bytes);
        os = obj_add_sym(O, 0, SEC_CONST, off, 0);
        O->syms[os].size = O->syms[os].dsize = size;
        O->syms[os].kind = 2;
        cx_mark(os);
        set_expr(e, ret, ir_addr(F, os, 0), 0);
        return 1;
    }
    if (ret->kind == TY_VOID) {
        set_expr(e, ret, 0, 0);
        return 1;
    }
    if (ret->kind == TY_PTR && val) {
        /* an address the evaluation made is nothing the program has */
        if (need)
            error_note(loc, 0, "its result is an address (a result holds numbers; only the null pointer is one)",
                       "call of '%s' is not a constant expression", cx_sym_name(sym));
        if (ct)
            replay(ct, n);
        return 0;
    }
    if (type_is_float(ret)) {
        set_expr(e, ret, ir_fconst_bits(F, type_ir(ret), val), 0);
        return 1;
    }
    if (type_is_int(ret) && type_size(ret) < 4) {
        /* (what the function leaves above a narrow result is nothing: abi_extend) */
        u32 w = (u32)type_size(ret) * 8;
        val &= ((u64)1 << w) - 1;
        if (!type_is_unsigned(ret) && ret->kind != TY_BOOL && (val >> (w - 1)) & 1)
            val |= ~(u64)0 << w;
    }
    set_expr(e, ret, ir_const(F, type_ir(ret), val), 0);
    e->konst = type_is_int(ret);
    return 1;
}

static Sym *last_fn_sym; /* the function named last, and the address that was its value: call() knows its callee by it */
static u32 last_fn_v;
static u8 *nr_blk;        /* blocks of the function being read that end in a call of a noreturn function */
static u32 nr_cap;

static void nr_mark(u32 b)
{
    if (b >= nr_cap) {
        u32 n = nr_cap ? nr_cap : 64;
        while (n <= b)
            n *= 2;
        nr_blk = (u8 *)xrealloc(nr_blk, n);
        memset(nr_blk + nr_cap, 0, n - nr_cap);
        nr_cap = n;
    }
    nr_blk[b] = 1;
}

/* -Wreturn-type: whether the block end, where the function's closing brace is, is come to from its entry (a block
   that ends in a call of a noreturn function goes nowhere) */
static int end_reached(u32 end)
{
    u32 *stack = (u32 *)xmalloc((F->nblk + 1) * 2 * sizeof(u32)), n = 0;
    u8 *seen = (u8 *)xmalloc(F->nblk + 1);
    int found = 0;
    memset(seen, 0, F->nblk + 1);
    stack[n++] = 1;
    seen[1] = 1;
    while (n && !found) {
        u32 b = stack[--n], k;
        Block *bk = &F->blk[b];
        if (b < nr_cap && nr_blk[b])
            continue;
        if (b == end) {
            found = 1;
            break;
        }
        for (k = 0; k < 2; k++) {
            u32 s = bk->term == TERM_JMP ? (k ? 0 : bk->succ[0]) : bk->term == TERM_BR ? bk->succ[k] : 0;
            if (s && s < F->nblk && !seen[s]) {
                seen[s] = 1;
                stack[n++] = s;
            }
        }
    }
    free(stack);
    free(seen);
    return found;
}

/* -Wformat: the class of a variadic argument as it is passed (i: integer, f: floating, p: pointer) and its size */
static int fmt_class(Type *t, u32 *size)
{
    t = unqual(t);
    if (t->kind == TY_ARRAY || t->kind == TY_FUNC) {
        *size = 8;
        return 'p';
    }
    if (type_is_int(t)) {
        *size = type_size(t) < 4 ? 4 : type_size(t);
        return 'i';
    }
    if (type_is_float(t) && !VK(t)) {
        *size = t->kind == TY_LDOUBLE ? 16 : 8;
        return 'f';
    }
    if (t->kind == TY_PTR) {
        *size = 8;
        return 'p';
    }
    *size = 0;
    return 'o';
}

static const char *fmt_what(int cl, u32 size)
{
    if (cl == 'i')
        return size == 8 ? "a 64-bit integer" : size == 2 ? "a 16-bit integer" : size == 1 ? "an 8-bit integer" : "a 32-bit integer";
    if (cl == 'f')
        return size == 16 ? "a long double" : size == 4 ? "a float" : "a double";
    if (cl == 'p')
        return "a pointer";
    return "something else";
}

/* -Wformat: the arguments of a call of printf or scanf (or one of their family) against its format, when that is a
   string literal. fmt: the index of the format among the arguments; a: the first argument it formats */
static void fmt_check(const char *fn, int scan, Type **aty, u32 *av, u32 n, u32 fmt, u32 a, u32 loc)
{
    Ins *fi;
    ObjSym *os;
    const char *p, *end;
    u32 k = a;
    if (fmt >= n || n > 64 || !av[fmt])
        return;
    fi = &F->ins[av[fmt]];
    if (fi->op != OP_ADDR || fi->b || aty[fmt]->kind != TY_PTR || type_size(aty[fmt]->base) != 1)
        return;
    os = &O->syms[fi->a];
    if (os->sec != SEC_CONST || os->name || !os->dsize || os->value + os->dsize > O->sec[SEC_CONST].len)
        return;
    p = (const char *)O->sec[SEC_CONST].p + os->value;
    end = p + os->dsize;
    if (memchr(p, '$', os->dsize))
        return; /* (positional arguments: not checked) */
    for (; p < end && *p; p++) {
        int len = 0, cl, want, star = 0;
        u32 wsize = 4, size;
        char conv;
        if (*p != '%')
            continue;
        p++;
        if (*p == '%')
            continue;
        if (scan && *p == '*') {
            star = 1;
            p++;
        }
        while (!scan && *p && strchr("-+ #0'I", *p))
            p++;
        for (;;) { /* width, then precision: '*' takes an int */
            if (*p == '*' && !scan) {
                if (k >= n) {
                    warnw(W_FORMAT, loc, "%s: the format wants more arguments than there are", fn);
                    return;
                }
                if (fmt_class(aty[k], &size) != 'i' || size != 4)
                    warnw(W_FORMAT, loc, "%s: argument %u: the format's '*' wants an int, the argument is %s", fn, k + 1,
                          fmt_what(fmt_class(aty[k], &size), size));
                k++;
                p++;
            } else {
                while (*p >= '0' && *p <= '9')
                    p++;
            }
            if (*p != '.' || scan)
                break;
            p++;
        }
        if (*p == 'h') {
            len = 'h';
            if (*++p == 'h')
                len = 'H', p++;
        } else if (*p == 'l') {
            len = 'l';
            if (*++p == 'l')
                len = 'q', p++;
        } else if (*p == 'L' || *p == 'q' || *p == 'j' || *p == 'z' || *p == 't') {
            len = *p == 'q' ? 'q' : *p;
            p++;
        }
        conv = *p;
        if (!conv)
            break;
        if (conv == 'm' || conv == '%')
            continue;
        if ((!scan && strchr("diouxXcn", conv)) || (scan && strchr("diouxXn", conv))) {
            want = 'i';
            wsize = len == 'l' || len == 'q' || len == 'j' || len == 'z' || len == 't' || len == 'L' ? 8 : 4;
            if (scan)
                wsize = len == 'H' ? 1 : len == 'h' ? 2 : wsize;
            if (conv == 'c' && !scan)
                wsize = 4;
        } else if (strchr("fFeEgGaA", conv)) {
            want = 'f';
            wsize = len == 'L' ? 16 : scan && len != 'l' ? 4 : 8;
        } else if (conv == 's' || conv == 'p' || (scan && (conv == 'c' || conv == '['))) {
            want = 'p';
            wsize = 8;
            if (conv == '[') {
                p++;
                if (*p == '^')
                    p++;
                if (*p == ']')
                    p++;
                while (p < end && *p && *p != ']')
                    p++;
            }
        } else {
            return; /* a conversion not known here: the rest is not checked */
        }
        if (star)
            continue;
        if (k >= n) {
            warnw(W_FORMAT, loc, "%s: the format wants more arguments than there are", fn);
            return;
        }
        cl = fmt_class(aty[k], &size);
        if (scan || (!scan && conv == 'n')) {
            /* a pointer to what is read */
            Type *b = cl == 'p' && unqual(aty[k])->kind == TY_PTR ? unqual(unqual(aty[k])->base) : 0;
            if (cl != 'p') {
                warnw(W_FORMAT, loc, "%s: argument %u: the format's %%%c wants a pointer, the argument is %s", fn, k + 1, conv,
                      fmt_what(cl, size));
            } else if (b && b->kind != TY_VOID && want != 'p') {
                u32 bs = type_size(b);
                int bc = type_is_int(b) ? 'i' : type_is_float(b) ? 'f' : 'o';
                if (bc != want || bs != wsize)
                    warnw(W_FORMAT, loc, "%s: argument %u: the format's %%%c wants a pointer to %s, the argument points to %s", fn,
                          k + 1, conv, fmt_what(want, wsize), fmt_what(bc, bs));
            }
        } else if (cl != want || (want != 'p' && size != wsize)) {
            if (!(want == 'p' && conv == 's' && cl == 'p'))
                warnw(W_FORMAT, loc, "%s: argument %u: the format's %%%c wants %s, the argument is %s", fn, k + 1, conv,
                      fmt_what(want, wsize), fmt_what(cl, size));
        } else if (conv == 's' && unqual(aty[k])->kind == TY_PTR && type_size(unqual(aty[k])->base) != (len == 'l' ? 4u : 1u) &&
                   unqual(aty[k])->base->kind != TY_VOID) {
            warnw(W_FORMAT, loc, "%s: argument %u: the format's %%s wants a pointer to characters", fn, k + 1);
        }
        k++;
    }
    if (k < n)
        warnw(W_FORMAT, loc, "%s: more arguments than the format uses", fn);
}

static void call(Expr *e)
{
    Type *ft = e->ty, *ret;
    u32 args[1040], nargs = 0, np = 0, callee, v, loc = tok.loc, ngr = 0, nfr = 0, words;
    int flags = 0, lx = opt_target == TARGET_LINUX, saved_stop = launch_stop, more;
    struct Launch lc = launch;
    Expr a, *pre = call_pre;
    u32 npre = call_npre, pi = 0, ms_sel = 0, fn_n = 0, fn_v[64];
    Type *fn_ty[64];
    Sym *csym = call_sym;
    Ms *msm = 0;

    call_pre = 0;
    call_sym = 0;
    launch.on = 0;
    launch_stop = 0;
    rvalue(e);
    if (e->ty->kind != TY_PTR || e->ty->base->kind != TY_FUNC)
        error_at(loc, "called object is not a function");
    ft = e->ty->base;
    ret = ft->base;
    callee = e->v;
    if (!csym && F->ins[callee].op == OP_ADDR && callee == last_fn_v)
        csym = last_fn_sym;
    if (!cx_pass && !lc.on && F->ins[callee].op == OP_ADDR && !F->ins[callee].b && cx_is_fn(F->ins[callee].a) &&
        cx_call(e, loc, pre, npre, csym))
        return;
    if (ms_all && F->ins[callee].op == OP_ADDR && !F->ins[callee].b && (msm = ms_of(F->ins[callee].a)) != 0) {
        /* the function has a [[mcc::static]] parameter: its first argument chooses the instance that is called */
        MsInst *in;
        u32 tab = 0, idx = 0, nat = 0;
        const Token *at = 0;
        if (!msm->body)
            error_at(loc, "'%s' has a [[mcc::static]] parameter: its definition must stand in this unit, before the call", intern_str(msm->s->name));
        if (pre) {
            if (!npre)
                error_at(loc, "too few arguments to function");
            a = pre[pi++];
        } else {
            if (tok.kind == T_RPAREN)
                error_at(loc, "too few arguments to function");
            if (lc.on) {
                /* a launch: the argument's tokens are kept, for its launch parameters to be read with each
                   instance's value where they name it as the argument does (ms_subst) */
                Token *buf = 0, *ct;
                u32 nb = 0, cap = 0, depth = 0;
                for (;;) {
                    int kd = tok.kind;
                    if (kd == T_EOF)
                        error_at(loc, "unexpected end of file in the arguments of a call");
                    if (!depth && (kd == T_COMMA || kd == T_RPAREN))
                        break;
                    if (nb == cap) {
                        cap = cap ? cap * 2 : 16;
                        buf = (Token *)xrealloc(buf, cap * sizeof(Token));
                    }
                    buf[nb++] = tok;
                    if (kd == T_LPAREN || kd == T_LBRACK || kd == T_LBRACE)
                        depth++;
                    else if (kd == T_RPAREN || kd == T_RBRACK || kd == T_RBRACE)
                        depth--;
                    next();
                }
                ct = (Token *)arena_alloc(&A, (nb ? nb : 1) * sizeof(Token));
                memcpy(ct, buf, nb * sizeof(Token));
                free(buf);
                replay(ct, nb);
                at = ct;
                nat = nb;
            }
            {
                u32 n0 = F->nins, s0 = F->nslots, k;
                assign_expr(&a);
                /* a launch: the row is named again in the launch parameters and in the facts made of them, so what
                   names it must give the same row each time: no call (one of a constexpr function with constant
                   arguments left none), no assignment, ++ or -- (a write to anything but a temporary of its own) */
                for (k = lc.on ? n0 : F->nins; k < F->nins; k++) {
                    Ins *x = &F->ins[k];
                    u32 d;
                    if (!x->blk)
                        continue; /* (not placed: read to see whether it is a constant) */
                    if (x->op == OP_CALL)
                        error_at(loc, "the argument of the [[mcc::static]] parameter of '%s' calls a function at run time (a launch reads it more than once: give it a variable)", intern_str(msm->s->name));
                    if (x->op != OP_STORE && x->op != OP_MEMCPY && x->op != OP_MEMZERO)
                        continue;
                    for (d = x->a; F->ins[d].op == OP_ADD || F->ins[d].op == OP_COPY; d = F->ins[d].a)
                        ;
                    if (F->ins[d].op != OP_SLOT || F->ins[d].a < s0)
                        error_at(loc, "the argument of the [[mcc::static]] parameter of '%s' changes something (a launch reads it more than once: no assignment, ++ or -- in it)", intern_str(msm->s->name));
                }
            }
            accept(T_COMMA);
        }
        ms_at = at;
        ms_nat = nat;
        in = ms_arg(msm, &a, loc, &tab, &idx, &lc);
        ms_at = 0;
        if (in) {
            ms_launched(msm, in, &lc);
            ft = in->fn->ty;
            callee = ir_addr(F, sym_obj(in->fn), 0);
        } else {
            ft = msm->insts->fn->ty;
            ms_sel = ir_load(F, IT_I64, M_64, ir_ins(F, OP_ADD, IT_I64, ir_addr(F, tab, 0), ir_ins(F, OP_SHL, IT_I64, idx, ir_const(F, IT_I32, 3))));
            callee = ms_sel;
        }
        csym = 0;
    }
    if (type_is_record(ret) && !vec_abi(ret)) {
        if (!type_complete(ret))
            error_at(loc, "function returns an incomplete type");
        /* a result that comes back in registers is stored as two doublewords */
        args[nargs++] = abi_words(ret) ? ir_slot_addr(F, ir_new_slot(F, 16, 8), 0) : new_temp(ret);
        flags = IF_SRET | x64_ret_flags(ret);
        if (opt_arch == ARCH_X64 && !abi_words(ret))
            ngr = 1; /* the address for the result is the first argument */
    }
    if (type_is_128(ret)) {
        /* both halves come back in registers, as a record of two doublewords would */
        args[nargs++] = ir_slot_addr(F, ir_new_slot(F, 16, 8), 0);
        flags = IF_SRET;
    }
    more = !pre && tok.kind != T_RPAREN;
    for (;;) {
        if (pre && pi < npre) {
            a = pre[pi++];
        } else if (more) {
            assign_expr(&a);
            more = accept(T_COMMA);
        } else if (csym && csym->pdef && !ft->oldstyle && np < ft->nparams && csym->pdef[np]) {
            /* C++: a default argument */
            replay(csym->pdef[np], csym->npdef[np] + 1);
            if (tok.kind == T_LBRACE && ft->params[np]->kind != TY_REF)
                compound_literal(&a, unqual(ft->params[np]));
            else
                assign_expr(&a);
            expect(T_SEMI);
        } else {
            break;
        }
        if (nargs >= 1024)
            error_at(loc, "too many arguments");
        if (!ft->oldstyle && np < ft->nparams && ft->params[np]->kind == TY_REF) {
            ref_addr(&a, ft->params[np]->base);
            args[nargs++] = a.v;
            ngr++;
            np++;
            continue;
        }
        rvalue(&a);
        if (fn_n < 64) {
            fn_ty[fn_n] = a.ty;
            fn_v[fn_n] = a.v;
        }
        fn_n++;
        if (!ft->oldstyle && np < ft->nparams) {
            Type *pt = ft->params[np];
            if (type_is_record(pt) && !type_is_record(a.ty) && (pt->canon ? pt->canon : pt)->transparent &&
                (pt->canon ? pt->canon : pt)->fields)
                pt = (pt->canon ? pt->canon : pt)->fields->ty; /* a member's value goes as the member would */
            if (special_pair(pt, a.ty))
                convert(&a, pt);
            if (type_is_record(pt) != type_is_record(a.ty))
                error_at(loc, "incompatible type for argument %u", np + 1);
            qual_keep(&a, pt, loc, "argument");
            int_ptr(&a, pt, loc, "argument");
            ptr_conv(&a, pt, loc, "argument");
            narrow_conv(&a, pt, loc, "argument");
            convert(&a, pt);
        } else {
            if (!ft->oldstyle && !ft->variadic)
                error_at(loc, "too many arguments to function");
            if (type_is_int(a.ty))
                convert(&a, type_promote(a.ty));
            else if (a.ty->kind == TY_FLOAT || a.ty->kind == TY_FLOAT16 || a.ty->kind == TY_BF16)
                convert(&a, ty_double);
        }
        if (a.ty->kind == TY_VOID)
            error_at(loc, "void value used as an argument");
        words = abi_words(a.ty);
        if (opt_arch == ARCH_X64 && (type_is_record(a.ty) || type_is_128(a.ty))) {
            nargs = x64_arg(&a, args, nargs, &ngr, &nfr);
        } else if (lx && type_is_record(a.ty) && !type_size(a.ty)) {
            /* an empty record is not passed at all */
        } else if (words || type_is_128(a.ty)) {
            int big = type_is_128(a.ty);
            if (big)
                words = 2;
            if (big && (ngr & 1) && ngr < 8) {
                args[nargs++] = ir_const(F, IT_I64, 0); /* starts at an even register */
                ngr++;
            }
            if (words == 2 && ngr == 7) {
                args[nargs++] = ir_const(F, IT_I64, 0); /* never split between x7 and the stack */
                ngr++;
            }
            args[nargs++] = big ? a.v : record_word(a.v, type_size(a.ty), 0);
            if (words == 2)
                args[nargs++] = big ? a.hi : record_word(a.v, type_size(a.ty), 8);
            ngr += words;
        } else {
            if (type_is_record(a.ty)) {
                u32 tmp = new_temp(a.ty);
                emit_mem(OP_MEMCPY, tmp, a.v, type_size(a.ty), type_align(a.ty));
                a.v = tmp;
                if (lc.on) {
                    /* a kernel's: the copy is in the host's memory, which a device need not see (the GPU of a Mac sees
                       the run time's arena only: cuda/metal.c). The run time is asked where the kernel is to find the
                       block; on the CPU that is where it is. (x86-64 passes the block itself: OP_BYVAL, below.) */
                    u32 ba[2], bid = intern_cstr("__mcuda_block");
                    Sym *bs;
                    names_reserve(bid);
                    bs = gsyms[bid];
                    if (!bs) {
                        bs = new_sym(bid, SK_VAR, type_func(ty_ulong, 0, 0, 0, 0, 1));
                        gsyms[bid] = bs;
                    }
                    ba[0] = tmp;
                    ba[1] = ir_const(F, IT_I64, type_size(a.ty));
                    a.v = ir_call(F, IT_I64, ir_addr(F, sym_obj(bs), 0), ba, 2, 0xffffffffU, 0);
                }
            }
            if (!type_is_float(a.ty))
                ngr++;
            else
                nfr++;
            args[nargs++] = a.v;
        }
        np++;
    }
    if (!pre)
        expect(T_RPAREN);
    launch_stop = saved_stop;
    if (!ft->oldstyle && np < ft->nparams)
        error_at(loc, "too few arguments to function");
    if (lc.on) {
        /* a kernel launch: the runtime gets the kernel's name and the address of each argument */
        u32 la[7], arr, k, nm;
        const char *kn;
        Ins *ci = &F->ins[callee];
        if (flags || (!ms_sel && (ci->op != OP_ADDR || ci->b)))
            error_at(loc, "a launch needs the name of a kernel that returns nothing");
        kn = ms_sel ? "" : O->syms[ci->a].name ? intern_str(O->syms[ci->a].name) : "";
        if (opt_target != TARGET_LINUX && kn[0] == '_')
            kn++;
        nm = string_sym((const u8 *)kn, strlen(kn) + 1);
        arr = ir_slot_addr(F, ir_new_slot(F, 8 * (nargs ? nargs : 1), 8), 0);
        for (k = 0; k < nargs; k++) {
            int it = F->ins[args[k]].ty;
            u32 cell;
            if (F->ins[args[k]].op == OP_BYVAL) {
                /* x86-64, an argument that is a block of memory: the kernel is given a copy of the block itself,
                   in whole doublewords, as it declares the parameter */
                u32 size = F->ins[args[k]].b, al = F->ins[args[k]].c, src = F->ins[args[k]].a;
                cell = ir_slot_addr(F, ir_new_slot(F, (size + 7) & ~7U, al > 8 ? al : 8), 0);
                ir_remove(F, args[k]);
                emit_mem(OP_MEMCPY, cell, src, size, al);
                ir_store(F, M_64, ir_ins(F, OP_ADD, IT_I64, arr, ir_const(F, IT_I64, 8 * k)), cell);
                continue;
            }
            cell = ir_slot_addr(F, ir_new_slot(F, 8, 8), 0);
            ir_store(F, it == IT_I32 ? M_32 : it == IT_I64 ? M_64 : it == IT_F32 ? M_F32 : M_F64, cell, args[k]);
            ir_store(F, M_64, ir_ins(F, OP_ADD, IT_I64, arr, ir_const(F, IT_I64, 8 * k)), cell);
        }
        la[0] = ir_addr(F, ptx_module(O), 0);
        la[1] = ms_sel ? ms_sel : ir_addr(F, nm, 0); /* (a [[mcc::static]] kernel at an index of the run: the name from the rows' table) */
        la[2] = lc.grid;
        la[3] = lc.block;
        la[4] = lc.shm;
        la[5] = lc.stream;
        la[6] = arr;
        {
            u32 id = intern_cstr("__mcuda_launch");
            Sym *ls;
            names_reserve(id);
            ls = gsyms[id];
            if (!ls) {
                ls = new_sym(id, SK_VAR, type_func(ty_int, 0, 0, 0, 0, 1));
                gsyms[id] = ls;
            }
            ir_call(F, IT_I32, ir_addr(F, sym_obj(ls), 0), la, 7, 0xffffffffU, 0);
        }
        set_expr(e, ty_void, 0, 0);
        return;
    }
    /* x86-64 host code: memcpy and memset (to 0) of a small constant size are block operations, as their builtins would be: the
       memcpy(&bits, &x, 4) of a type pun then becomes a register move once the two locals are values (a call kept
       both in memory, and cost a call: surfcomp's float_ulp, the f16 / volcomp bit readers) */
    if (!flags && nargs == 3 && F->cur && !cur_fn_dev && opt_arch == ARCH_X64 && F->ins[callee].op == OP_ADDR && !F->ins[callee].b && O->syms[F->ins[callee].a].name) {
        const char *cn = intern_str(O->syms[F->ins[callee].a].name);
        u64 n, c0;
        if (opt_target != TARGET_LINUX && cn[0] == '_')
            cn++;
        if (ir_is_const(F, args[2], &n) && n > 0 && n <= 64) {
            if (strcmp(cn, "memcpy") == 0 && (n == 1 || n == 2 || n == 4 || n == 8)) {
                /* one scalar: a load and a store (x86-64 takes them unaligned), so that a local on either side
                   is a value at once, as the w of memcpy(&w, p, 8) in a bit reader */
                int m = n == 1 ? M_8U : n == 2 ? M_16U : n == 4 ? M_32 : M_64;
                u8 mf = ir_mem_flags;
                /* (bytes of whatever type is there, not an int or a long: IF_PUN, or a store of a float before
                   it was taken not to reach what the memcpy reads) */
                ir_mem_flags = IF_PUN;
                ir_store(F, m, args[0], ir_load(F, n == 8 ? IT_I64 : IT_I32, m, args[1]));
                ir_mem_flags = mf;
                set_expr(e, ret, args[0], 0);
                return;
            }
            if (strcmp(cn, "memcpy") == 0) {
                emit_mem(OP_MEMCPY, args[0], args[1], n, 1);
                set_expr(e, ret, args[0], 0);
                return;
            }
            if (strcmp(cn, "memset") == 0 && ir_is_const(F, args[1], &c0) && (c0 & 255) == 0) {
                emit_mem(OP_MEMZERO, args[0], 0, n, 1);
                set_expr(e, ret, args[0], 0);
                return;
            }
        }
    }
    /* fmax, fmin (f): y > x ? y : x is maxss / maxsd (x when unordered), then y where x is a NaN (a branch that is
       never taken in practice): what clang makes of them, NaNs and signed zeros alike, without the call */
    if (!flags && nargs == 2 && F->cur && !cur_fn_dev && opt_arch == ARCH_X64 && F->ins[callee].op == OP_ADDR &&
        !F->ins[callee].b && O->syms[F->ins[callee].a].name && type_is_float(ret)) {
        const char *cn = intern_str(O->syms[F->ins[callee].a].name);
        int it = type_ir(ret), mx = strcmp(cn, it == IT_F32 ? "fmaxf" : "fmax") == 0, mn = strcmp(cn, it == IT_F32 ? "fminf" : "fmin") == 0;
        if ((mx || mn) && (it == IT_F32 || it == IT_F64) && F->ins[args[0]].ty == it && F->ins[args[1]].ty == it) {
            u32 x = args[0], y = args[1], t, r;
            t = ir_raw(F, OP_SELECT, it, ir_ins(F, mx ? OP_FGT : OP_FLT, IT_I32, y, x), y);
            F->ins[t].c = x;
            ir_append(F, F->cur, t);
            r = ir_raw(F, OP_SELECT, it, ir_ins(F, OP_FNE, IT_I32, x, x), y);
            F->ins[r].c = t;
            ir_append(F, F->cur, r);
            set_expr(e, ret, r, 0);
            return;
        }
    }
    /* The C library's number classification, which <math.h> calls under __SUPPORT_SNAN__ (mcc defines it, so isnan,
       isinf, isfinite and signbit come here as __isnan(f), __isinf(f), __finite(f), __signbit(f)): comparisons in line.
       A call each time otherwise, in the guards of hot loops (ufsm has ~230 of them), which also kept what the loop
       holds in caller-saved registers off them and its loads from being reused. Same results as the library's:
       __isinf is 1 for +inf, -1 for -inf; the others 1 or 0. MCC_NOFPCLASS: the calls. */
    if (!flags && nargs == 1 && F->cur && !cur_fn_dev && opt_arch == ARCH_X64 && F->ins[callee].op == OP_ADDR &&
        !F->ins[callee].b && O->syms[F->ins[callee].a].name && type_is_int(ret) && type_ir(ret) == IT_I32 &&
        (F->ins[args[0]].ty == IT_F32 || F->ins[args[0]].ty == IT_F64) && !getenv("MCC_NOFPCLASS")) {
        const char *cn = intern_str(O->syms[F->ins[callee].a].name);
        int it = F->ins[args[0]].ty, f32 = it == IT_F32, k = -1;
        static const char *const nm[4][3] = {{"__isnan", "isnan", "isnanf"}, {"__isinf", "isinf", "isinff"},
                                              {"__finite", "finite", "finitef"}, {"__signbit", "", ""}};
        int j;
        for (j = 0; j < 4 && k < 0; j++) {
            /* (the double names; float ones carry an f: __isnanf, isnanf) */
            char b0[16];
            size_t l0 = strlen(nm[j][0]);
            memcpy(b0, nm[j][0], l0);
            b0[l0] = 'f';
            b0[l0 + 1] = 0;
            if (strcmp(cn, f32 ? b0 : nm[j][0]) == 0 || (f32 ? (nm[j][2][0] && strcmp(cn, nm[j][2]) == 0)
                                                               : (nm[j][1][0] && strcmp(cn, nm[j][1]) == 0)))
                k = j;
        }
        if (k >= 0) {
            /* x != x, x == +-inf, -inf < x < +inf: comparisons, which vectorise (a loop that counts NaNs is 19 times
               faster than with tests on the bits, which have no vector form yet). They stay true to the number under
               -ffinite-math-only because of a rule every transformation keeps (ir.h, FP_FINITE): a comparison of a value
               with itself, or with an infinite constant, is a test of the value's class and is never decided without
               looking. The infinities are made by their bits. */
            u64 infb = f32 ? (u64)0x7f800000 : (u64)0x7ff << 52, sgnb = f32 ? (u64)0x80000000 : (u64)1 << 63;
            u32 x = args[0], r, pinf = ir_fconst_bits(F, it, infb), ninf = ir_fconst_bits(F, it, infb | sgnb);
            if (k == 0) {
                r = ir_ins(F, OP_FNE, IT_I32, x, x);
            } else if (k == 1) {
                u32 sq43_ = ir_const(F, IT_I32, (u64)-1);
                u32 sq44_ = ir_ins(F, OP_FEQ, IT_I32, x, ninf);
                u32 t = ir_raw(F, OP_SELECT, IT_I32, sq44_, sq43_);
                {
                    u32 z0 = ir_const(F, IT_I32, 0);
                    F->ins[t].c = z0;
                }
                ir_append(F, F->cur, t);
                {
                    u32 sq45_ = ir_const(F, IT_I32, 1);
                    u32 sq46_ = ir_ins(F, OP_FEQ, IT_I32, x, pinf);
                    r = ir_raw(F, OP_SELECT, IT_I32, sq46_, sq45_);
                }
                F->ins[r].c = t;
                ir_append(F, F->cur, r);
            } else if (k == 2) {
                /* both false for a NaN */
                {
                    u32 sq47_ = ir_ins(F, OP_FGT, IT_I32, x, ninf);
                    u32 sq48_ = ir_ins(F, OP_FLT, IT_I32, x, pinf);
                    r = ir_ins(F, OP_AND, IT_I32, sq48_, sq47_);
                }
            } else {
                int bt = f32 ? IT_I32 : IT_I64;
                {
                    u32 sq49_ = ir_const(F, bt, 0);
                    u32 sq50_ = ir_ins(F, OP_BITCAST, bt, x, 0);
                    r = ir_ins(F, OP_SLT, IT_I32, sq50_, sq49_);
                }
            }
            set_expr(e, ret, r, 0);
            return;
        }
    }
    /* abs, labs, llabs: a negation and a select (a call through the PLT each time otherwise) */
    if (!flags && nargs == 1 && F->cur && !cur_fn_dev && opt_arch == ARCH_X64 && F->ins[callee].op == OP_ADDR &&
        !F->ins[callee].b && O->syms[F->ins[callee].a].name && type_is_int(ret)) {
        const char *cn = intern_str(O->syms[F->ins[callee].a].name);
        int it = F->ins[args[0]].ty;
        if ((strcmp(cn, "abs") == 0 && it == IT_I32) || ((strcmp(cn, "labs") == 0 || strcmp(cn, "llabs") == 0) && it == IT_I64)) {
            u32 x = args[0];
            u32 sq51_ = ir_ins(F, OP_NEG, it, x, 0);
            u32 sq52_ = ir_ins(F, OP_SLT, IT_I32, x, ir_const(F, it, 0));
            u32 sel = ir_raw(F, OP_SELECT, it, sq52_, sq51_);
            F->ins[sel].c = x;
            ir_append(F, F->cur, sel);
            set_expr(e, ret, sel, 0);
            return;
        }
    }
    /* ldexp (x, k), scalbn (x, k), k a constant: x * 2^k, which rounds as the library's does (once, also into the
       subnormals); not where the library would set errno. MCC_NOLDEXP: the call. */
    if (!flags && nargs == 2 && F->cur && !cur_fn_dev && opt_arch == ARCH_X64 && !opt_math_errno && F->ins[callee].op == OP_ADDR &&
        !F->ins[callee].b && O->syms[F->ins[callee].a].name && type_is_float(ret) && F->ins[args[1]].ty == IT_I32 &&
        F->ins[args[0]].ty == type_ir(ret) && !getenv("MCC_NOLDEXP")) {
        const char *cn = intern_str(O->syms[F->ins[callee].a].name);
        int f32 = type_ir(ret) == IT_F32;
        u64 kc;
        if (strcmp(cn, f32 ? "ldexpf" : "ldexp") == 0 || strcmp(cn, f32 ? "scalbnf" : "scalbn") == 0) {
            if (ir_is_const(F, args[1], &kc)) {
                i32 k = (i32)(u32)kc;
                if (k >= (f32 ? -126 : -1022) && k <= (f32 ? 127 : 1023)) {
                    u64 bits = f32 ? (u64)(u32)(k + 127) << 23 : (u64)(u32)(k + 1023) << 52;
                    set_expr(e, ret, ir_ins(F, OP_FMUL, type_ir(ret), args[0], ir_fconst_bits(F, type_ir(ret), bits)), 0);
                    return;
                }
            }
        }
    }
    /* (x86-64: a function without a prototype may be variadic too, and is called like one) */
    v = ir_call(F, flags ? IT_VOID : vec_abi(ret) ? vec_ity(vec_abi(ret)) : type_ir(ret), callee, args, nargs,
                ft->variadic ? ft->nparams + (flags ? 1 : 0) : opt_arch == ARCH_X64 && ft->oldstyle ? nargs : 0xffffffffU, flags);
    cx_last_call = v;
    if (!flags && F->cur && !cur_fn_dev && opt_arch == ARCH_X64 && type_is_float(ret) && F->ins[callee].op == OP_ADDR &&
        !F->ins[callee].b && O->syms[F->ins[callee].a].name && pure_math(intern_str(O->syms[F->ins[callee].a].name)))
        F->ins[v].flags |= IF_PURE;
    /* the C library's allocators: the result is the address of new memory (opt.c, roots_apart). Not one this file
       defines itself (so far): an allocator of its own may hand out a global array that is also used by name */
    if (!flags && F->cur && !cur_fn_dev && opt_alias_roots() && ret->kind == TY_PTR && F->ins[callee].op == OP_ADDR &&
        !F->ins[callee].b && O->syms[F->ins[callee].a].name && O->syms[F->ins[callee].a].sec == SEC_UNDEF && F->ins[v].op == OP_CALL) {
        const char *cn = intern_str(O->syms[F->ins[callee].a].name);
        if (strcmp(cn, "malloc") == 0 || strcmp(cn, "calloc") == 0 || strcmp(cn, "realloc") == 0 || strcmp(cn, "aligned_alloc") == 0)
            F->ins[v].flags |= IF_FRESH;
    }
    if (csym && F->cur && (csym->aflags & AT_NORETURN))
        nr_mark(F->cur);
    else if (csym && F->cur && !csym->local && !csym->is_static) {
        /* the C library's, whatever its headers say */
        static const char *const nr[] = {"exit", "_exit", "_Exit", "abort", "quick_exit", "longjmp", "siglongjmp",
                                         "__assert_fail", "pthread_exit", "err", "errx", "verr", "verrx", 0};
        const char *cn = intern_str(csym->name);
        int q;
        for (q = 0; nr[q]; q++)
            if (strcmp(cn, nr[q]) == 0)
                nr_mark(F->cur);
    }
    if (csym && !csym->local && ft->variadic && !cur_fn_dev && !opt_dev_parse && warn_on(W_FORMAT) && live()) {
        static const struct { const char *n; u8 fmt, a, scan; } ff[] = {
            {"printf", 0, 1, 0}, {"fprintf", 1, 2, 0}, {"dprintf", 1, 2, 0}, {"sprintf", 1, 2, 0}, {"snprintf", 2, 3, 0},
            {"asprintf", 1, 2, 0}, {"scanf", 0, 1, 1}, {"fscanf", 1, 2, 1}, {"sscanf", 1, 2, 1}, {0, 0, 0, 0}};
        const char *cn = intern_str(csym->name);
        int q;
        for (q = 0; ff[q].n; q++)
            if (strcmp(cn, ff[q].n) == 0) {
                fmt_check(cn, ff[q].scan, fn_ty, fn_v, fn_n, ff[q].fmt, ff[q].a, loc);
                break;
            }
        if (!ff[q].n && csym->fmt && (csym->fmt & 0xff)) /* (n 0: a va_list, not checked) */
            fmt_check(cn, (csym->fmt >> 16) == 2, fn_ty, fn_v, fn_n, ((csym->fmt >> 8) & 0xff) - 1, (csym->fmt & 0xff) - 1, loc);
    }
    nd_call = csym && (csym->aflags & AT_NODISCARD) && ret->kind != TY_VOID ? v : 0;
    /* and its functions that write nothing but errno (opt.c, call_nowrite) */
    if (!flags && F->cur && !cur_fn_dev && opt_alias_roots() && F->ins[callee].op == OP_ADDR && !F->ins[callee].b &&
        O->syms[F->ins[callee].a].name && O->syms[F->ins[callee].a].sec == SEC_UNDEF && F->ins[v].op == OP_CALL && !F->ins[v].flags) {
        static const char *const nw[] = {"getenv", "strlen", "strnlen", "strcmp", "strncmp", "strcasecmp", "strncasecmp", "memcmp",
                                         "strchr", "strrchr", "strstr", "memchr", "atoi", "atol", "atoll", "atof", "abs", "labs",
                                         "llabs", "lround", "lroundf", "llround", "llroundf", "lrint", "lrintf", "llrint",
                                         "llrintf", 0};
        const char *cn = intern_str(O->syms[F->ins[callee].a].name);
        int q;
        for (q = 0; nw[q]; q++)
            if (strcmp(cn, nw[q]) == 0)
                F->ins[v].flags |= IF_NOWRITE;
    }
    if (!flags && vec_abi(ret)) {
        u32 tmp = new_temp(ret);
        ir_store(F, vec_abi(ret), tmp, v);
        set_expr(e, ret, tmp, 0);
    } else if (flags && type_is_128(ret)) {
        F->ins[v].mem = 16;
        v = ir_load(F, IT_I64, M_64, args[0]);
        set_expr(e, ret, v, 0);
        e->hi = ir_load(F, IT_I64, M_64, ir_ins(F, OP_ADD, IT_I64, args[0], ir_const(F, IT_I64, 8)));
    } else if (flags) {
        if (abi_words(ret))
            F->ins[v].mem = (u8)type_size(ret);
        set_expr(e, ret, args[0], 0);
    } else if (ret->kind == TY_REF) {
        set_expr(e, ret->base, v, 1); /* C++: the object the function returned */
    } else {
        set_expr(e, ret, abi_extend(ret, v), 0);
    }
}

static void member(Expr *e, int arrow)
{
    Field *f;
    Type *t;
    u64 off = 0;
    if (arrow) {
        rvalue(e);
        if (e->ty->kind != TY_PTR)
            error_at(tok.loc, "'->' applied to a non-pointer");
        if (opt_san & (SAN_NULL | SAN_ALIGN))
            ub_deref(e->v, e->ty->base, 'M', tok.loc);
        e->ty = e->ty->base;
        e->lval = 1;
    }
    if (!type_is_record(e->ty))
        error_at(tok.loc, "member access on a non-structure");
    if (!type_complete(e->ty))
        error_at(tok.loc, "member access on an incomplete type");
    if (tok.kind != T_IDENT)
        error_at(tok.loc, "expected member name");
    f = type_member(e->ty, tok.v, &off);
    if (!f)
        error_at(tok.loc, "no member named '%s'", intern_str(tok.v));
    next();
    t = f->ty;
    if (e->ty->quals & ~(Q_ATOMIC | Q_PUN))
        t = type_qual(t, e->ty->quals & ~(Q_ATOMIC | Q_PUN));
    if ((e->ty->quals & Q_PUN) || member_puns(e->ty, f->name) > 0)
        t = type_pun(t); /* what is read and written through a union may be read and written as another type too */
    e->v = ir_ins(F, OP_ADD, IT_I64, e->v, ir_const(F, IT_I64, off));
    if (opt_san && !f->next)
        ub_flex_v = e->v;
    e->ty = t;
    e->lval = 1;
    e->bitoff = f->bitoff;
    e->bitwidth = f->bitwidth;
}

/* ---- atomic objects ---- */

/* Can an object of type t be read, written and updated atomically? */
static int atomic_able(Type *t)
{
    u64 n;
    if (!type_is_scalar(t) || type_is_128(t) || !type_complete(t))
        return 0;
    n = type_size(t);
    return n == 1 || n == 2 || n == 4 || n == 8;
}

/* One atomic operation on an object of type t (see IF_ATOMIC); the result is the old contents, as bits. */
static u32 atomic_call(int kind, Type *t, u32 *args, u32 nargs, int relaxed)
{
    u64 n = t ? type_size(t) : 4;
    u32 lg = n == 1 ? 0 : n == 2 ? 1 : n == 4 ? 2 : 3;
    return ir_call(F, kind == ATOM_STORE || kind == ATOM_FENCE ? IT_VOID : lg == 3 ? IT_I64 : IT_I32,
                   ir_const(F, IT_I64, (u64)kind | lg << 8 | (relaxed ? 0x1000 : 0)), args, nargs, nargs, IF_ATOMIC);
}

/* A value of type t as the bits an atomic operation works on: zero-extended, floating values moved over. */
static u32 atomic_raw(Type *t, u32 v)
{
    int it = type_ir(t);
    if (it == IT_F32 || it == IT_F64) {
        u32 slot = ir_slot_addr(F, ir_new_slot(F, 8, 8), 0);
        ir_store(F, it == IT_F32 ? M_F32 : M_F64, slot, v);
        return ir_load(F, it == IT_F32 ? IT_I32 : IT_I64, it == IT_F32 ? M_32 : M_64, slot);
    }
    if (type_size(t) == 1)
        return ir_ins(F, OP_ZEXT8, IT_I32, v, 0);
    if (type_size(t) == 2)
        return ir_ins(F, OP_ZEXT16, IT_I32, v, 0);
    return v;
}

/* And back. */
static u32 atomic_value(Type *t, u32 raw)
{
    int it = type_ir(t);
    if (it == IT_F32 || it == IT_F64) {
        u32 slot = ir_slot_addr(F, ir_new_slot(F, 8, 8), 0);
        ir_store(F, it == IT_F32 ? M_32 : M_64, slot, raw);
        return ir_load(F, it, it == IT_F32 ? M_F32 : M_F64, slot);
    }
    if (type_size(t) <= 2 && !type_is_unsigned(t) && t->kind != TY_BOOL)
        return ir_ins(F, type_size(t) == 1 ? OP_SEXT8 : OP_SEXT16, IT_I32, raw, 0);
    return raw;
}

static int atomic_lvalue(Expr *e)
{
    return e->lval && (e->ty->quals & Q_ATOMIC) && !e->bitwidth && atomic_able(e->ty);
}

/* lv op= r on an atomic object, as one atomic step. *lv becomes the new value, or with post the old one. */
static void atomic_rmw(Expr *lv, int op, Expr *r, u32 loc, int post)
{
    Type *t = unqual(lv->ty);
    Expr old, nw, d;
    u32 args[3], kind = 0;
    switch (op) {
    case T_PLUS: kind = ATOM_ADD; break;
    case T_MINUS: kind = ATOM_SUB; break;
    case T_AMP: kind = ATOM_AND; break;
    case T_PIPE: kind = ATOM_OR; break;
    case T_CARET: kind = ATOM_XOR; break;
    }
    if (kind && type_is_int(r->ty) && !type_is_128(r->ty) &&
        ((type_is_int(t) && t->kind != TY_BOOL) || (t->kind == TY_PTR && kind <= ATOM_SUB))) {
        /* the processor's own exchange loop does these */
        d = *r;
        if (t->kind == TY_PTR) {
            u64 size = t->base->kind == TY_VOID || t->base->kind == TY_FUNC ? 1 : type_size(t->base);
            convert(&d, ty_long);
            d.v = ir_ins(F, OP_MUL, IT_I64, d.v, ir_const(F, IT_I64, size));
        } else {
            convert(&d, t);
        }
        args[0] = lv->v;
        args[1] = d.v;
        set_expr(&old, t, atomic_value(t, atomic_call((int)kind, t, args, 2, 0)), 0);
        if (!post) {
            if (t->kind == TY_PTR) {
                old.v = ir_ins(F, kind == ATOM_ADD ? OP_ADD : OP_SUB, IT_I64, old.v, d.v);
            } else {
                binop(op, &old, &d, loc);
                convert(&old, t);
            }
        }
        *lv = old;
        return;
    }
    /* anything else: work the new value out and put it there if the old one still is */
    {
        int rit = type_size(t) == 8 ? IT_I64 : IT_I32, rmem = rit == IT_I64 ? M_64 : M_32, live = F->cur != 0;
        u32 slot = ir_slot_addr(F, ir_new_slot(F, 8, 8), 0), loop = ir_new_block(F), done = ir_new_block(F);
        u32 prev, oraw;
        args[0] = lv->v;
        ir_store(F, rmem, slot, atomic_call(ATOM_LOAD, t, args, 1, 0));
        if (live) {
            ir_jmp(F, loop);
            F->cur = loop;
        }
        oraw = ir_load(F, rit, rmem, slot);
        set_expr(&old, t, atomic_value(t, oraw), 0);
        nw = old;
        d = *r;
        binop(op, &nw, &d, loc);
        convert(&nw, t);
        args[0] = lv->v;
        args[1] = oraw;
        args[2] = atomic_raw(t, nw.v);
        prev = atomic_call(ATOM_CAS, t, args, 3, 0);
        ir_store(F, rmem, slot, prev);
        if (live && F->cur) {
            ir_br(F, ir_ins(F, OP_EQ, IT_I32, prev, oraw), done, loop);
            F->cur = done;
        }
        *lv = post ? old : nw;
        lv->konst = 0;
    }
}

/* Is the memory order that follows the relaxed one? (Any other is treated as the strictest.) */
static int atomic_order(void)
{
    Expr x;
    u64 c;
    assign_expr(&x);
    rvalue(&x);
    return ir_is_const(F, x.v, &c) && c == 0;
}

static int atomic_opname(const char *s, size_t n)
{
    static const char *const names[] = {"add", "sub", "and", "or", "xor", "nand"};
    int k;
    for (k = 0; k < 6; k++)
        if (strlen(names[k]) == n && strncmp(s, names[k], n) == 0)
            return ATOM_ADD + k;
    return -1;
}

/* A pointer argument of an atomic builtin; *t becomes the type of what it points to. */
static u32 atomic_ptr(Type **t)
{
    Expr a;
    assign_expr(&a);
    rvalue(&a);
    if (a.ty->kind != TY_PTR || !atomic_able(a.ty->base))
        error_at(tok.loc, "atomic operation on an object that is not a scalar of 1, 2, 4 or 8 bytes");
    *t = unqual(a.ty->base);
    return a.v;
}

/* A value argument, converted to t, as bits. */
static u32 atomic_arg(Type *t, Expr *x)
{
    assign_expr(x);
    rvalue(x);
    if (!type_is_scalar(x->ty))
        error_at(tok.loc, "scalar value required");
    convert(x, t);
    return atomic_raw(t, x->v);
}

/* The value after an update of kind kind, from the value before. */
static u32 atomic_after(int kind, Type *t, u32 old, u32 v)
{
    static const u8 ops[] = {OP_ADD, OP_SUB, OP_AND, OP_OR, OP_XOR, OP_AND};
    int it = type_ir(t);
    Expr x;
    u32 r = ir_ins(F, ops[kind - ATOM_ADD], it, old, v);
    if (kind == ATOM_NAND)
        r = ir_ins(F, OP_NOT, it, r, 0);
    set_expr(&x, it == IT_I64 ? ty_ulong : ty_int, r, 0);
    convert(&x, t);
    return x.v;
}

/* The __atomic_ and __sync_ builtins; the current token is their name, nm. */
static int atomic_builtin(Expr *e, const char *nm)
{
    int sync = nm[2] == 's', kind = -1, after = 0, relaxed = 0;
    const char *b = nm + (sync ? 7 : 9);
    size_t n = strlen(b);
    Type *t;
    Expr x, y;
    u32 args[3], raw;

    if (strncmp(nm, "__atomic_", 9) != 0 && strncmp(nm, "__sync_", 7) != 0)
        return 0;
    if (sync && n > 10 && strncmp(b, "fetch_and_", 10) == 0) {
        kind = atomic_opname(b + 10, n - 10);
    } else if (sync && n > 10 && strcmp(b + n - 10, "_and_fetch") == 0) {
        kind = atomic_opname(b, n - 10);
        after = 1;
    } else if (!sync && n > 6 && strncmp(b, "fetch_", 6) == 0) {
        kind = atomic_opname(b + 6, n - 6);
    } else if (!sync && n > 6 && strcmp(b + n - 6, "_fetch") == 0) {
        kind = atomic_opname(b, n - 6);
        after = 1;
    }
    if (kind >= 0) {
        next();
        expect(T_LPAREN);
        args[0] = atomic_ptr(&t);
        expect(T_COMMA);
        args[1] = atomic_arg(t, &x);
        if (!sync) {
            expect(T_COMMA);
            relaxed = atomic_order();
        }
        raw = atomic_value(t, atomic_call(kind, t, args, 2, relaxed));
        set_expr(e, t, after ? atomic_after(kind, t, raw, x.v) : raw, 0);
    } else if (sync ? strcmp(b, "synchronize") == 0 : strcmp(b, "thread_fence") == 0 || strcmp(b, "signal_fence") == 0) {
        next();
        expect(T_LPAREN);
        if (!sync)
            atomic_order();
        if (b[0] != 's' || sync)
            atomic_call(ATOM_FENCE, 0, args, 0, 0);
        set_expr(e, ty_void, 0, 0);
    } else if (!sync && (strcmp(b, "always_lock_free") == 0 || strcmp(b, "is_lock_free") == 0)) {
        next();
        expect(T_LPAREN);
        dead_expr(&x);
        expect(T_COMMA);
        dead_expr(&x);
        set_int(e, ty_int, 1);
    } else if (!sync && (strcmp(b, "load_n") == 0 || strcmp(b, "load") == 0)) {
        next();
        expect(T_LPAREN);
        args[0] = atomic_ptr(&t);
        expect(T_COMMA);
        if (b[4]) {
            relaxed = atomic_order();
            set_expr(e, t, atomic_value(t, atomic_call(ATOM_LOAD, t, args, 1, relaxed)), 0);
        } else {
            assign_expr(&y);
            rvalue(&y);
            expect(T_COMMA);
            relaxed = atomic_order();
            ir_store(F, type_mem(t), y.v, atomic_value(t, atomic_call(ATOM_LOAD, t, args, 1, relaxed)));
            set_expr(e, ty_void, 0, 0);
        }
    } else if (sync ? strcmp(b, "lock_release") == 0 : strcmp(b, "store_n") == 0 || strcmp(b, "store") == 0 ||
                                                         strcmp(b, "clear") == 0) {
        next();
        expect(T_LPAREN);
        args[0] = atomic_ptr(&t);
        if (sync || b[0] == 'c') {
            args[1] = ir_const(F, type_size(t) == 8 ? IT_I64 : IT_I32, 0);
        } else {
            expect(T_COMMA);
            if (b[5]) {
                args[1] = atomic_arg(t, &x);
            } else {
                assign_expr(&y);
                rvalue(&y);
                args[1] = atomic_raw(t, ir_load(F, type_ir(t), type_mem(t), y.v));
            }
        }
        if (!sync) {
            expect(T_COMMA);
            relaxed = atomic_order();
        }
        atomic_call(ATOM_STORE, t, args, 2, relaxed);
        set_expr(e, ty_void, 0, 0);
    } else if (sync ? strcmp(b, "lock_test_and_set") == 0 : strcmp(b, "exchange_n") == 0 || strcmp(b, "exchange") == 0 ||
                                                              strcmp(b, "test_and_set") == 0) {
        int generic = !sync && b[0] == 'e' && !b[8];
        next();
        expect(T_LPAREN);
        args[0] = atomic_ptr(&t);
        if (!sync && b[0] == 't') {
            args[1] = ir_const(F, type_size(t) == 8 ? IT_I64 : IT_I32, 1);
        } else {
            expect(T_COMMA);
            if (generic) {
                assign_expr(&y);
                rvalue(&y);
                args[1] = atomic_raw(t, ir_load(F, type_ir(t), type_mem(t), y.v));
                expect(T_COMMA);
                assign_expr(&y);
                rvalue(&y);
            } else {
                args[1] = atomic_arg(t, &x);
            }
        }
        if (!sync) {
            expect(T_COMMA);
            relaxed = atomic_order();
        }
        raw = atomic_value(t, atomic_call(ATOM_XCHG, t, args, 2, relaxed));
        if (generic) {
            ir_store(F, type_mem(t), y.v, raw);
            set_expr(e, ty_void, 0, 0);
        } else if (!sync && b[0] == 't') {
            set_expr(e, ty_bool, ir_ins(F, OP_NE, IT_I32, raw, ir_const(F, type_ir(t), 0)), 0);
        } else {
            set_expr(e, t, raw, 0);
        }
    } else if (sync ? strcmp(b, "bool_compare_and_swap") == 0 || strcmp(b, "val_compare_and_swap") == 0
                    : strcmp(b, "compare_exchange_n") == 0 || strcmp(b, "compare_exchange") == 0) {
        u32 ok, expected = 0;
        next();
        expect(T_LPAREN);
        args[0] = atomic_ptr(&t);
        expect(T_COMMA);
        if (sync) {
            args[1] = atomic_arg(t, &x);
        } else {
            assign_expr(&y);
            rvalue(&y);
            if (y.ty->kind != TY_PTR)
                error_at(tok.loc, "pointer to the expected value required");
            expected = y.v;
            args[1] = atomic_raw(t, ir_load(F, type_ir(t), type_mem(t), expected));
        }
        expect(T_COMMA);
        if (!sync && !b[16]) {
            assign_expr(&y);
            rvalue(&y);
            args[2] = atomic_raw(t, ir_load(F, type_ir(t), type_mem(t), y.v));
        } else {
            args[2] = atomic_arg(t, &x);
        }
        if (!sync) {
            expect(T_COMMA);
            dead_expr(&x); /* weak: the strong form serves */
            expect(T_COMMA);
            relaxed = atomic_order();
            expect(T_COMMA);
            atomic_order();
        }
        raw = atomic_call(ATOM_CAS, t, args, 3, relaxed);
        ok = ir_ins(F, OP_EQ, IT_I32, raw, args[1]);
        if (!sync && F->cur) {
            /* the value found goes back to the caller when it was not the expected one */
            u32 fail = ir_new_block(F), done = ir_new_block(F);
            ir_br(F, ok, done, fail);
            F->cur = fail;
            ir_store(F, type_mem(t), expected, atomic_value(t, raw));
            ir_jmp(F, done);
            F->cur = done;
        }
        if (sync && b[0] == 'v')
            set_expr(e, t, atomic_value(t, raw), 0);
        else
            set_expr(e, ty_bool, ok, 0);
    } else {
        return 0;
    }
    while (accept(T_COMMA))
        dead_expr(&x); /* the __sync_ forms take a list of variables to no purpose */
    expect(T_RPAREN);
    return 1;
}

static void incdec(Expr *e, int op, int post)
{
    Expr lv, old, one;
    need_lvalue(e);
    need_modifiable(e, tok.loc, op == T_PLUS ? "increment of" : "decrement of");
    if (atomic_lvalue(e)) {
        set_int(&one, ty_int, 1);
        atomic_rmw(e, op, &one, tok.loc, post);
        return;
    }
    lv = *e;
    rvalue(e);
    old = *e;
    if (!type_is_scalar(e->ty))
        error_at(tok.loc, "invalid operand to increment");
    set_int(&one, ty_int, 1);
    binop(op, e, &one, tok.loc);
    assign(&lv, e);
    *e = post ? old : lv;
}

/* Ends code that was read with no block to put it in (an operand that is not evaluated). Statements in it
   ("0 ? 1 : ({ if (x) y = 1; 2; })", or a label there) open blocks all the same; the last is left with nowhere to
   go on to, and is closed on itself: every block has a terminator, and a jump to a label in such an expression,
   which has no meaning, does not run on into whatever follows. */
static void dead_close(void)
{
    if (F->cur)
        ir_jmp(F, F->cur);
    F->cur = 0;
}

/* Parses an expression that is not to be evaluated. */
static void dead_expr(Expr *e)
{
    u32 saved = F->cur;
    F->cur = 0;
    assign_expr(e);
    dead_close();
    F->cur = saved;
}

/* ({ ... }): the current token is the brace. */
static void stmt_expr(Expr *e)
{
    Expr saved_val = sv_val;
    int saved_has = sv_has;
    next();
    push_scope();
    sv_has = 0;
    while (tok.kind != T_RBRACE) {
        if (tok.kind == T_EOF)
            error_at(tok.loc, "expected '}'");
        sv_has = 0;
        sv_pending = 1;
        block_item();
        sv_pending = 0;
    }
    next();
    pop_scope();
    if (sv_has) {
        *e = sv_val;
        e->konst = 0;
    } else
        set_expr(e, ty_void, 0, 0);
    sv_val = saved_val;
    sv_has = saved_has;
}

/* Could v become a constant when the function is inlined? Only if it is
   computed from constants and local variables alone. */
static int pure_tree(u32 v, int depth)
{
    Ins *i = &F->ins[v];
    u32 *ops, n, k;
    if (depth > 48)
        return 0;
    switch (i->op) {
    case OP_CONST: case OP_FCONST: case OP_SLOT: case OP_ADDR:
        return 1;
    case OP_LOAD:
        return F->ins[i->a].op == OP_SLOT;
    }
    if (i->op < OP_ADD || i->op > OP_POPCNT)
        return 0;
    IR_OPS(F, i, ops, n);
    for (k = 0; k < n; k++)
        if (!pure_tree(ops[k], depth + 1))
            return 0;
    return 1;
}

/* the header that declares a C library function, for the diagnostic on a call without its declaration; 0 if not known */
static const char *libc_header(const char *nm)
{
    static const char *const math[] = {"acos", "asin", "atan", "atan2", "cos", "sin", "tan", "acosh", "asinh", "atanh", "cosh",
        "sinh", "tanh", "exp", "exp2", "expm1", "frexp", "ldexp", "log", "log10", "log1p", "log2", "logb", "ilogb", "modf",
        "scalbn", "scalbln", "cbrt", "fabs", "hypot", "pow", "sqrt", "erf", "erfc", "lgamma", "tgamma", "ceil", "floor",
        "nearbyint", "rint", "lrint", "llrint", "round", "lround", "llround", "trunc", "fmod", "remainder", "remquo",
        "copysign", "nan", "nextafter", "nexttoward", "fdim", "fmax", "fmin", "fma", "isnan", "isinf", "isfinite",
        "signbit", "fpclassify", "sincos", "exp10", 0};
    static const struct { const char *h, *names; } t[] = {
        {"stdlib.h", " malloc calloc realloc free aligned_alloc posix_memalign abort exit _Exit atexit quick_exit getenv setenv "
                     "unsetenv system atoi atol atoll atof strtol strtoll strtoul strtoull strtod strtof strtold qsort bsearch "
                     "abs labs llabs div ldiv lldiv rand srand mkstemp realpath "},
        {"string.h", " memcpy memmove memset memcmp memchr strlen strnlen strcmp strncmp strcpy strncpy strcat strncat strchr "
                     "strrchr strstr strdup strndup strerror strtok strtok_r strspn strcspn strpbrk strcoll memmem stpcpy "},
        {"strings.h", " strcasecmp strncasecmp bzero bcmp ffs "},
        {"stdio.h", " printf fprintf sprintf snprintf vprintf vfprintf vsprintf vsnprintf dprintf asprintf scanf fscanf sscanf "
                    "puts fputs fputc putc putchar getc getchar fgetc fgets ungetc fopen fdopen freopen fclose fflush fread "
                    "fwrite fseek fseeko ftell ftello rewind feof ferror clearerr perror remove rename tmpfile setvbuf fileno "
                    "popen pclose getline "},
        {"ctype.h", " isalnum isalpha isblank iscntrl isdigit isgraph islower isprint ispunct isspace isupper isxdigit tolower "
                    "toupper "},
        {"time.h", " time clock difftime mktime gmtime localtime gmtime_r localtime_r strftime clock_gettime nanosleep "},
        {"unistd.h", " read write close lseek pread pwrite unlink access sleep usleep getpid fork execv execvp pipe dup dup2 "
                     "sysconf ftruncate fsync getcwd chdir isatty "},
        {"fcntl.h", " open openat fcntl "},
        {"sys/mman.h", " mmap munmap mprotect madvise "},
        {"assert.h", " assert "},
        {"setjmp.h", " setjmp longjmp "},
        {"signal.h", " signal raise sigaction kill "},
        {"threads.h", " thrd_create thrd_join mtx_init mtx_lock mtx_unlock cnd_wait cnd_signal "},
    };
    char w[64];
    size_t n = strlen(nm), k;
    for (k = 0; math[k]; k++) {
        size_t m = strlen(math[k]);
        if (strncmp(nm, math[k], m) == 0 && (n == m || (n == m + 1 && (nm[m] == 'f' || nm[m] == 'l'))))
            return "math.h";
    }
    if (strncmp(nm, "pthread_", 8) == 0)
        return "pthread.h";
    if (strncmp(nm, "atomic_", 7) == 0)
        return "stdatomic.h";
    if (n + 3 > sizeof w)
        return 0;
    sprintf(w, " %s ", nm);
    for (k = 0; k < sizeof t / sizeof t[0]; k++)
        if (strstr(t[k].names, w))
            return t[k].h;
    return 0;
}

/* a call to the undeclared function NAME at LOC (C): an error from C99 on (C99 removed implicit declarations, C23 has no int
   f() at all), else a warning; -fpermissive / -Wno-error=implicit-function-declaration ask for the C89 rule back, still with
   the warning. A known library function names its header: a double function taken as int returns garbage (phasecmp.c) */
static void implicit_call(u32 loc, u32 name)
{
    const char *nm = intern_str(name), *h = libc_header(nm);
    char hint[64];
    hint[0] = 0;
    if (h)
        sprintf(hint, " (include <%s>)", h);
    if (opt_c99 && !(opt_permissive & PERM_IMPLICIT_FN))
        error_at(loc, "call to undeclared function '%s'%s; ISO C99 and later do not support implicit function declarations",
                 nm, hint);
    warn_at(loc, "implicit declaration of function '%s' as int %s()%s", nm, nm, hint);
}

static Sym *implicit_func(u32 name, Type *ret)
{
    Sym *s;
    names_reserve(name);
    s = gsyms[name];
    if (!s) {
        s = new_sym(name, SK_VAR, type_func(ret, 0, 0, 0, 0, 1));
        gsyms[name] = s;
    }
    return s;
}

/* Handles the current identifier if it names a builtin: returns 1 with the
   result in *e, or 0 (possibly after renaming the token to the library
   function the builtin stands for). */
/* ---- x86-64: vectors in registers ----
   In x86-64 host code a GNU vector of 16 or 32 bytes (__m128, __m256 ...) is one value of type IT_V128 or
   IT_V256 when it is computed: it is read and written whole (M_V128, M_V256), so the slot of a local
   vector becomes an SSA value, and lane arithmetic is one instruction. Elsewhere vectors stay records
   handled lane by lane. */

/* M_V128 / M_V256 for a vector type that is one register in x86-64 host code, else 0 */
static int vec_memx(Type *t)
{
    u64 n;
    if (opt_arch != ARCH_X64 || cur_fn_dev || VK(t) != 1)
        return 0;
    n = type_size(t);
    return n == 16 ? M_V128 : n == 32 ? M_V256 : n == 64 && (opt_avx512 || cur_fn_avx512) ? M_V512 : 0;
}

/* vec_memx where AVX may be used for it (-mavx2 or the like, or a function with target("avx...")): copies,
   operators and arguments of vectors. Intrinsics are AVX whatever is asked (the program asked for them). */
static int vec_mem(Type *t)
{
    return opt_avx || cur_fn_avx ? vec_memx(t) : 0;
}

/* x86-64, the System V convention: M_V128 / M_V256 / M_V512 for a type that is passed and returned in one vector
   register, else 0. That is a GNU vector (of 16 bytes whatever the options say: its eightbytes are of class SSE and
   SSEUP, one xmm register, not the two a record of four floats takes; of 32 or 64 bytes where AVX may be used, else
   it travels in memory as any large record), and a structure, union or array of one element that is nothing but
   one such vector (struct { __m128 v; }: the same classes). */
static int vec_abi(Type *t)
{
    Field *fl;
    u64 n;
    int m, in = 0;
    if (opt_arch != ARCH_X64 || cur_fn_dev || !type_complete(t))
        return 0;
    if (VK(t) == 1) {
        m = vec_memx(t);
        return m == M_V128 || opt_avx || cur_fn_avx ? m : 0;
    }
    n = type_size(t);
    if (n != 16 && n != 32 && n != 64)
        return 0;
    if (t->kind == TY_ARRAY)
        return t->len == 1 ? vec_abi(t->base) : 0;
    if (!type_is_record(t) || VK(t))
        return 0;
    for (fl = t->canon->fields; fl; fl = fl->next) {
        if (fl->bitwidth || !type_complete(fl->ty))
            return 0;
        if (!type_size(fl->ty))
            continue;
        /* the one member of a structure, or every member of a union (__m128 and __m128i are both SSE, SSEUP) */
        if (fl->off || type_size(fl->ty) != n || !(m = vec_abi(fl->ty)) || (in && in != m))
            return 0;
        in = m;
    }
    return in;
}

static int vec_ity(int mem)
{
    return mem == M_V512 ? IT_V512 : mem == M_V256 ? IT_V256 : IT_V128;
}

/* the lane kind (M_*) of vector type t, or -1 if its lanes have no instructions (half floats) */
static int vec_lane(Type *t)
{
    Type *et = t->canon->base;
    u64 s = type_size(et);
    int uns = type_is_unsigned(et);
    if (type_is_float(et))
        return et->kind == TY_FLOAT ? M_F32 : et->kind == TY_DOUBLE ? M_F64 : -1;
    return s == 1 ? (uns ? M_8U : M_8S) : s == 2 ? (uns ? M_16U : M_16S) : s == 4 ? M_32 : s == 8 ? M_64 : -1;
}

/* An instruction appended as it is (no folding: its mem is the lane kind). */
static u32 vec_ins(int op, int ty, int lane, u32 a, u32 b)
{
    u32 v = ir_raw(F, op, ty, a, b);
    F->ins[v].mem = (u8)lane;
    if (F->cur)
        ir_append(F, F->cur, v);
    return v;
}

/* the vector value of e (of vector type vt with lanes lane): the register, or a scalar in every lane */
static u32 vec_operand(Expr *e, Type *vt, int lane)
{
    int mem = vec_memx(vt);
    Expr s;
    if (VK(e->ty))
        return ir_load(F, vec_ity(mem), mem, e->v);
    s = *e;
    convert(&s, vt->canon->base);
    return vec_ins(OP_VSPLAT, vec_ity(mem), lane, s.v, 0);
}

/* e = a new temporary of vector type t holding v */
static void vec_result(Expr *e, Type *t, u32 v)
{
    int mem = vec_memx(t);
    u32 tmp = new_temp(t);
    ir_store(F, mem, tmp, v);
    set_expr(e, t, tmp, 0);
}

static u32 xi_call(const char *name, int ty, u32 a, u32 b, u32 c, u32 n)
{
    u32 args[3];
    int id = x86i_find(name);
    if (id < 0)
        die("internal: no intrinsic %s", name);
    args[0] = a;
    args[1] = b;
    args[2] = c;
    return ir_xi(F, ty, (u32)id, args, n);
}

/* l op r on vectors that are registers, as instructions; 0 if there are none for it (then lane by lane) */
static int vec_binop_x64(int op, Expr *l, Expr *r)
{
    Type *vt = VK(l->ty) ? l->ty->canon : r->ty->canon, *rt = vt;
    int mem = vec_mem(vt), lane = vec_lane(vt), ity, fl, bits, uns, iop = 0;
    int cmp = op >= T_LT && op <= T_NE;
    u32 a, b, v;
    if (!mem || lane < 0 || (VK(l->ty) && VK(r->ty) && l->ty->canon != r->ty->canon))
        return 0;
    ity = vec_ity(mem);
    fl = lane == M_F32 || lane == M_F64;
    bits = (int)type_size(vt->base) * 8;
    uns = type_is_unsigned(vt->base);
    switch (op) {
    case T_PLUS: iop = fl ? OP_FADD : OP_ADD; break;
    case T_MINUS: iop = fl ? OP_FSUB : OP_SUB; break;
    case T_STAR: iop = fl ? OP_FMUL : (bits == 16 || bits == 32) ? OP_MUL : 0; break;
    case T_SLASH: iop = fl ? OP_FDIV : 0; break;
    case T_AMP: iop = fl ? 0 : OP_AND; break;
    case T_PIPE: iop = fl ? 0 : OP_OR; break;
    case T_CARET: iop = fl ? 0 : OP_XOR; break;
    case T_SHL:
    case T_SHR:
        if (fl || bits == 8 || !VK(l->ty) || (op == T_SHR && !uns && bits == 64))
            return 0;
        if (VK(r->ty) && bits == 16)
            return 0;
        if (!VK(r->ty) && !type_is_int(r->ty))
            return 0;
        iop = op == T_SHL ? OP_SHL : uns ? OP_SHR : OP_SAR;
        a = ir_load(F, ity, mem, l->v);
        if (VK(r->ty)) {
            b = ir_load(F, ity, mem, r->v);
        } else {
            Expr s = *r;
            rvalue(&s);
            convert(&s, ty_int);
            b = s.v;
        }
        vec_result(l, vt, vec_ins(iop, ity, lane, a, b));
        return 1;
    default:
        if (!cmp)
            return 0;
    }
    if (cmp && mem == M_V512)
        return 0; /* lane by lane */
    if (cmp) {
        static const char *const fcmp[2] = {"mm_cmp_ps", "mm256_cmp_ps"}, *const dcmp[2] = {"mm_cmp_pd", "mm256_cmp_pd"};
        static const char *const eqn[2][4] = {{"mm_cmpeq_epi8", "mm_cmpeq_epi16", "mm_cmpeq_epi32", "mm_cmpeq_epi64"},
                                              {"mm256_cmpeq_epi8", "mm256_cmpeq_epi16", "mm256_cmpeq_epi32", "mm256_cmpeq_epi64"}};
        static const char *const gtn[2][4] = {{"mm_cmpgt_epi8", "mm_cmpgt_epi16", "mm_cmpgt_epi32", "mm_cmpgt_epi64"},
                                              {"mm256_cmpgt_epi8", "mm256_cmpgt_epi16", "mm256_cmpgt_epi32", "mm256_cmpgt_epi64"}};
        int w = mem == M_V256, k = bits == 8 ? 0 : bits == 16 ? 1 : bits == 32 ? 2 : 3, inv = 0, swap = 0;
        rt = type_vector(int_of_size(type_size(vt->base)), (u32)vt->len, 1);
        if (!fl && uns && op != T_EQ && op != T_NE)
            return 0;
        a = vec_operand(l, vt, lane);
        b = vec_operand(r, vt, lane);
        if (fl) {
            int pred = op == T_EQ ? 0 : op == T_NE ? 4 : op == T_LT ? 1 : op == T_LE ? 2 : op == T_GT ? 14 : 13;
            v = xi_call(lane == M_F32 ? fcmp[w] : dcmp[w], ity, a, b, ir_const(F, IT_I32, (u64)pred), 3);
        } else {
            const char *nm;
            switch (op) {
            case T_EQ: nm = eqn[w][k]; break;
            case T_NE: nm = eqn[w][k]; inv = 1; break;
            case T_GT: nm = gtn[w][k]; break;
            case T_LT: nm = gtn[w][k]; swap = 1; break;
            case T_LE: nm = gtn[w][k]; inv = 1; break;
            default: nm = gtn[w][k]; swap = 1; inv = 1; break; /* a >= b: not b > a */
            }
            v = swap ? xi_call(nm, ity, b, a, 0, 2) : xi_call(nm, ity, a, b, 0, 2);
            if (inv)
                v = vec_ins(OP_NOT, ity, M_32, v, 0);
        }
        vec_result(l, rt, v);
        return 1;
    }
    if (!iop)
        return 0;
    a = vec_operand(l, vt, lane);
    b = vec_operand(r, vt, lane);
    vec_result(l, vt, vec_ins(iop, ity, lane, a, b));
    return 1;
}

static int vec_unary_x64(int op, Expr *e)
{
    Type *vt = e->ty->canon;
    int mem = vec_mem(vt), lane = vec_lane(vt), fl = lane == M_F32 || lane == M_F64;
    u32 a;
    if (!mem || lane < 0 || (op != T_MINUS && op != T_TILDE) || (op == T_TILDE && fl))
        return 0;
    a = ir_load(F, vec_ity(mem), mem, e->v);
    vec_result(e, vt, vec_ins(op == T_TILDE ? OP_NOT : fl ? OP_FNEG : OP_NEG, vec_ity(mem), lane, a, 0));
    return 1;
}

/* A vector wider than the registers there are (64 bytes without AVX-512, 128 bytes and more with it) that is a whole
   number of them: the type of one part (32 bytes, or 64 with AVX-512) and how many parts, else 0. Such a vector stays
   a record in memory, but its arithmetic is done a register at a time, not a lane at a time. */
static Type *vec_part(Type *t, u32 *parts)
{
    u64 size, ps;
    Type *vt;
    if (opt_arch != ARCH_X64 || cur_fn_dev || VK(t) != 1 || !(opt_avx || cur_fn_avx) || getenv("MCC_NOVPARTS"))
        return 0;
    vt = t->canon;
    size = type_size(vt);
    ps = opt_avx512 || cur_fn_avx512 ? 64 : 32;
    if (size <= ps || size % ps || vt->len % (size / ps) || vec_lane(vt) < 0)
        return 0;
    *parts = (u32)(size / ps);
    return type_vector(vt->base, (u32)(vt->len / (size / ps)), 1);
}

/* part j (of type pt) of the vector e, or e itself if it is a scalar */
static void vec_part_of(Expr *e, Type *pt, u32 j, Expr *out)
{
    *out = *e;
    if (VK(e->ty) == 1)
        set_expr(out, pt, j ? ir_ins(F, OP_ADD, IT_I64, e->v, ir_const(F, IT_I64, j * type_size(pt))) : e->v, 0);
}

/* l op r part by part (vec_part); 0 if the vectors have no such parts or the parts no instruction for op */
static int vec_binop_parts(int op, Expr *l, Expr *r)
{
    Type *vt = VK(l->ty) ? l->ty->canon : r->ty->canon, *rt = vt, *pt;
    u32 parts = 0, j, tmp = 0, pv;
    int pmem;
    if (VK(l->ty) && VK(r->ty) && l->ty->canon != r->ty->canon)
        return 0;
    pt = vec_part(vt, &parts);
    if (!pt)
        return 0;
    if (op >= T_LT && op <= T_NE)
        rt = type_vector(int_of_size(type_size(vt->base)), (u32)vt->len, 1);
    for (j = 0; j < parts; j++) {
        Expr a, b;
        vec_part_of(l, pt, j, &a);
        vec_part_of(r, pt, j, &b);
        if (!vec_binop_x64(op, &a, &b))
            return 0; /* (the first part: nothing is made yet but loads that nothing reads) */
        if (j == 0)
            tmp = new_temp(rt);
        pmem = vec_memx(a.ty);
        pv = ir_load(F, vec_ity(pmem), pmem, a.v);
        ir_store(F, pmem, j ? ir_ins(F, OP_ADD, IT_I64, tmp, ir_const(F, IT_I64, j * type_size(pt))) : tmp, pv);
    }
    set_expr(l, rt, tmp, 0);
    return 1;
}

static int vec_unary_parts(int op, Expr *e)
{
    Type *vt = e->ty->canon, *pt;
    u32 parts = 0, j, tmp = 0, pv;
    int pmem;
    pt = vec_part(vt, &parts);
    if (!pt)
        return 0;
    for (j = 0; j < parts; j++) {
        Expr a;
        vec_part_of(e, pt, j, &a);
        if (!vec_unary_x64(op, &a))
            return 0;
        if (j == 0)
            tmp = new_temp(vt);
        pmem = vec_memx(a.ty);
        pv = ir_load(F, vec_ity(pmem), pmem, a.v);
        ir_store(F, pmem, j ? ir_ins(F, OP_ADD, IT_I64, tmp, ir_const(F, IT_I64, j * type_size(pt))) : tmp, pv);
    }
    set_expr(e, vt, tmp, 0);
    return 1;
}

/* a constant vector of n 32-bit lanes, from read-only data */
static u32 vec_const32(const i32 *lane, u32 n)
{
    u8 b[32];
    u32 k;
    memset(b, 0, sizeof b);
    for (k = 0; k < n; k++)
        put_u32le(b + 4 * k, (u32)lane[k]);
    return ir_load(F, n == 8 ? IT_V256 : IT_V128, n == 8 ? M_V256 : M_V128, ir_addr(F, string_sym_al(b, 4 * n, 4 * n), 0));
}

/* __builtin_shufflevector of vectors that are registers, lanes of 4 or 8 bytes, as many as there are: vpermd
   (vpermilps) of each source and a blend; 0 if it is not that */
static int shuffle_x64(Expr *e, Expr *v2, const i64 *idx, u32 n)
{
    Type *vt = e->ty->canon;
    int mem = vec_mem(vt);
    u32 len = (u32)vt->len, es = (u32)type_size(vt->base) / 4, nd, k, j, blend = 0, a, b, ra = 0, rb = 0, v;
    i32 ia[8], ib[8];
    int w;
    if (!mem || mem == M_V512 || n != len || (es != 1 && es != 2) || vec_lane(vt) < 0)
        return 0;
    nd = (u32)type_size(vt) / 4;
    w = mem == M_V256;
    for (k = 0; k < n; k++)
        for (j = 0; j < es; j++) {
            u32 d = k * es + j;
            i64 s = idx[k] < 0 ? 0 : idx[k];
            if (s >= (i64)len) {
                ib[d] = (i32)((u32)(s - len) * es + j);
                ia[d] = 0;
                blend |= 1u << d;
            } else {
                ia[d] = (i32)((u32)s * es + j);
                ib[d] = 0;
            }
        }
    a = ir_load(F, vec_ity(mem), mem, e->v);
    b = ir_load(F, vec_ity(mem), mem, v2->v);
    if (blend != (1u << nd) - 1)
        ra = xi_call(w ? "mm256_permutevar8x32_epi32" : "mm_permutevar_ps", vec_ity(mem), a, vec_const32(ia, nd), 0, 2);
    if (blend)
        rb = xi_call(w ? "mm256_permutevar8x32_epi32" : "mm_permutevar_ps", vec_ity(mem), b, vec_const32(ib, nd), 0, 2);
    v = !blend ? ra : !ra ? rb : xi_call(w ? "mm256_blend_epi32" : "mm_blend_epi32", vec_ity(mem), ra, rb, ir_const(F, IT_I32, blend), 3);
    vec_result(e, vt, v);
    return 1;
}

/* __builtin_convertvector to a vector that is a register, where one instruction does it; 0 if not */
static int convert_x64(Expr *e, Type *vt)
{
    Type *st = e->ty->canon;
    int mem = vec_mem(vt), dl = vec_lane(vt), sl = vec_lane(st), smem = vec_memx(st);
    u32 n = (u32)vt->len, ss = (u32)type_size(st->base), ds = (u32)type_size(vt->base), a;
    const char *nm = 0;
    if (!mem || mem == M_V512 || smem == M_V512 || dl < 0 || sl < 0 || (u32)st->len != n)
        return 0;
    if (ss == 4 && ds == 4 && smem == mem) {
        if (sl == M_32 && dl == M_F32 && !type_is_unsigned(st->base))
            nm = mem == M_V256 ? "mm256_cvtepi32_ps" : "mm_cvtepi32_ps";
        else if (sl == M_F32 && dl == M_32 && !type_is_unsigned(vt->base))
            nm = mem == M_V256 ? "mm256_cvttps_epi32" : "mm_cvttps_epi32";
        else if ((sl == M_32) == (dl == M_32))
            nm = "";
        if (!nm)
            return 0;
        a = ir_load(F, vec_ity(mem), mem, e->v);
        vec_result(e, vt, *nm ? xi_call(nm, vec_ity(mem), a, 0, 0, 1) : a);
        return 1;
    }
    if (ds <= ss || dl == M_F32 || dl == M_F64 || sl == M_F32 || sl == M_F64 || mem != M_V256)
        return 0;
    /* widening integers into 256 bits: the source is the low part of a 128-bit register */
    if (ss * n == 8)
        a = xi_call("mm_loadl_epi64", IT_V128, e->v, 0, 0, 1);
    else if (ss * n == 16)
        a = ir_load(F, IT_V128, M_V128, e->v);
    else
        return 0;
    {
        int u = type_is_unsigned(st->base);
        if (ss == 1 && ds == 2)
            nm = u ? "mm256_cvtepu8_epi16" : "mm256_cvtepi8_epi16";
        else if (ss == 1 && ds == 4)
            nm = u ? "mm256_cvtepu8_epi32" : "mm256_cvtepi8_epi32";
        else if (ss == 1 && ds == 8)
            nm = u ? "mm256_cvtepu8_epi64" : "mm256_cvtepi8_epi64";
        else if (ss == 2 && ds == 4)
            nm = u ? "mm256_cvtepu16_epi32" : "mm256_cvtepi16_epi32";
        else if (ss == 2 && ds == 8)
            nm = u ? "mm256_cvtepu16_epi64" : "mm256_cvtepi16_epi64";
        else if (ss == 4 && ds == 8)
            nm = u ? "mm256_cvtepu32_epi64" : "mm256_cvtepi32_epi64";
        else
            return 0;
    }
    vec_result(e, vt, xi_call(nm, IT_V256, a, 0, 0, 1));
    return 1;
}

/* a read-only vector constant of n bytes, aligned to its size (no load of it crosses a cache line) */
static u32 vec_const_sym(const u8 *b, u32 n)
{
    u64 off = obj_reserve(O, SEC_CONST, n, n);
    u32 sym;
    buf_put(&O->sec[SEC_CONST], b, n);
    sym = obj_add_sym(O, 0, SEC_CONST, off, 0);
    O->syms[sym].dsize = n;
    return sym;
}

/* the vector type of an intrinsic's operand or result */
static Type *xt_type(int xt)
{
    switch (xt) {
    case XT_M512: return type_vector(ty_float, 16, 1);
    case XT_M512D: return type_vector(ty_double, 8, 1);
    case XT_M512I: return type_vector(ty_llong, 8, 1);
    case XT_M256: return type_vector(ty_float, 8, 1);
    case XT_M256D: return type_vector(ty_double, 4, 1);
    case XT_M256I: return type_vector(ty_llong, 4, 1);
    case XT_M128: return type_vector(ty_float, 4, 1);
    case XT_M128D: return type_vector(ty_double, 2, 1);
    case XT_M128I: return type_vector(ty_llong, 2, 1);
    case XT_I8: return ty_char;
    case XT_I16: return ty_short;
    case XT_U16: return ty_ushort;
    case XT_I32: return ty_int;
    case XT_U32: return ty_uint;
    case XT_I64: return ty_llong;
    case XT_U64: return ty_ullong;
    case XT_F32: return ty_float;
    case XT_F64: return ty_double;
    case XT_PTR: return type_ptr(ty_void);
    case XT_IMM: return ty_int;
    }
    return ty_void;
}

static int xt_vec(int xt)
{
    return xt >= XT_M512 && xt <= XT_M128I;
}

/* __builtin_x86_NAME(...): the intrinsic _NAME of <immintrin.h> */
static void x86_intrinsic(Expr *e, const char *name, u32 loc)
{
    int id = x86i_find(name), k, n;
    const X86I *x;
    u32 args[32], v, rty, tmp;
    Type *rt;
    if (id < 0)
        error_at(loc, "unknown intrinsic _%s", name);
    if (opt_arch != ARCH_X64 || cur_fn_dev)
        error_at(loc, "_%s: x86-64 intrinsics are for x86-64 host code", name);
    x = &x86i_tab[id];
    n = x->nargs;
    if (!opt_avx512 && !cur_fn_avx512 && (x->ret == XT_M512 || x->ret == XT_M512D || x->ret == XT_M512I || (x->arg[0] >= XT_M512 && x->arg[0] <= XT_M512I) ||
                        (x->arg[1] >= XT_M512 && x->arg[1] <= XT_M512I) || x->kind == XK_KTEST))
        error_at(loc, "_%s needs AVX-512 (-mavx512f, -march=x86-64-v4 ...)", name);
    next();
    expect(T_LPAREN);
    for (k = 0; k < n; k++) {
        int xt = x->kind == XK_SET || x->kind == XK_SETR ? x->arg[0] : x->arg[k];
        Expr a;
        if (k)
            expect(T_COMMA);
        assign_expr(&a);
        rvalue(&a);
        if (xt_vec(xt)) {
            Type *want = xt_type(xt);
            if (!VK(a.ty) || type_size(a.ty) != type_size(want))
                error_at(loc, "argument %d of _%s must be a %d-byte vector", k + 1, name, (int)type_size(want));
            args[k] = ir_load(F, vec_ity(vec_memx(want)), vec_memx(want), a.v);
        } else if (xt == XT_PTR) {
            if (a.ty->kind != TY_PTR && !type_is_int(a.ty))
                error_at(loc, "argument %d of _%s must be an address", k + 1, name);
            convert(&a, a.ty->kind == TY_PTR ? a.ty : ty_long);
            args[k] = a.v;
        } else {
            u64 cv;
            convert(&a, xt_type(xt));
            if (xt == XT_IMM && !ir_is_const(F, a.v, &cv) && x->kind != XK_VEX)
                error_at(loc, "argument %d of _%s must be a constant", k + 1, name);
            args[k] = a.v;
        }
    }
    expect(T_RPAREN);
    rt = xt_type(x->ret);
    rty = xt_vec(x->ret) ? (u32)vec_ity(vec_memx(rt)) : x->ret == XT_VOID ? IT_VOID : (u32)type_ir(rt);
    switch (x->kind) {
    case XK_LOAD:
        v = ir_load(F, (int)rty, vec_memx(rt), args[0]);
        break;
    case XK_STORE:
        ir_store(F, vec_memx(xt_type(x->arg[1])), args[0], args[1]);
        set_expr(e, ty_void, 0, 0);
        return;
    case XK_ZERO:
        v = ir_const(F, (int)rty, 0);
        break;
    case XK_SPLAT:
        v = vec_ins(OP_VSPLAT, (int)rty, (int)x->extra, args[0], 0);
        break;
    case XK_CAST:
        v = args[0];
        break;
    case XK_SET:
    case XK_SETR: {
        /* through memory: the lanes one by one, then the whole; all of them constants: read-only data */
        Type *et = xt_type(x->arg[0]);
        u64 es = type_size(et);
        if (!xt_vec(x->arg[0]) && type_size(rt) <= 64) {
            u8 b[64];
            for (k = 0; k < n; k++) {
                Ins *c = &F->ins[args[k]];
                u64 bits = (u64)c->a | (u64)c->b << 32, j;
                if (c->op != OP_CONST && c->op != OP_FCONST)
                    break;
                for (j = 0; j < es; j++)
                    b[(u64)(x->kind == XK_SET ? n - 1 - k : k) * es + j] = (u8)(bits >> (8 * j));
            }
            if (k == n) {
                v = ir_load(F, (int)rty, vec_memx(rt), ir_addr(F, vec_const_sym(b, (u32)type_size(rt)), 0));
                break;
            }
        }
        tmp = new_temp(rt);
        for (k = 0; k < n; k++) {
            u32 at = ir_ins(F, OP_ADD, IT_I64, tmp, ir_const(F, IT_I64, (u64)(x->kind == XK_SET ? n - 1 - k : k) * es));
            if (xt_vec(x->arg[0]))
                ir_store(F, vec_memx(et), at, args[k]);
            else
                store_val(et, at, args[k]);
        }
        v = ir_load(F, (int)rty, vec_memx(rt), tmp);
        break;
    }
    case XK_VSTM:
        /* the low 4 or 8 bytes, through a general register */
        if (XE_OPC(x->enc) == 0x7e) {
            v = xi_call("mm_cvtsi128_si32", IT_I32, args[1], 0, 0, 1);
            ir_store(F, M_32, args[0], v);
        } else {
            v = xi_call("mm_cvtsi128_si64", IT_I64, args[1], 0, 0, 1);
            ir_store(F, M_64, args[0], v);
        }
        set_expr(e, ty_void, 0, 0);
        return;
    default:
        v = ir_xi(F, (int)rty, (u32)id, args, (u32)n);
        if (x->kind == XK_RAW || x->kind == XK_PREFETCH)
            F->ins[v].flags = XI_EFFECT;
        break;
    }
    if (xt_vec(x->ret)) {
        vec_result(e, rt, v);
    } else if (x->ret == XT_VOID) {
        set_expr(e, ty_void, 0, 0);
    } else {
        set_expr(e, rt, v, 0);
        if (x->ret == XT_U16)
            e->v = ir_ins(F, OP_AND, IT_I32, v, ir_const(F, IT_I32, 0xffff));
    }
}

/* __builtin_cpu_supports("name"): asked of the processor (cpuid) where the program runs */
static void cpu_supports(Expr *e, u32 loc)
{
    static const struct { const char *name; u8 leaf, reg, bit; } feats[] = {
        {"sse3", 1, 2, 0}, {"pclmul", 1, 2, 1}, {"ssse3", 1, 2, 9}, {"fma", 1, 2, 12}, {"cmpxchg16b", 1, 2, 13},
        {"sse4.1", 1, 2, 19}, {"sse4.2", 1, 2, 20}, {"movbe", 1, 2, 22}, {"popcnt", 1, 2, 23}, {"aes", 1, 2, 25},
        {"avx", 1, 2, 28}, {"f16c", 1, 2, 29}, {"rdrnd", 1, 2, 30}, {"cmov", 1, 3, 15}, {"mmx", 1, 3, 23},
        {"sse", 1, 3, 25}, {"sse2", 1, 3, 26}, {"bmi", 7, 1, 3}, {"avx2", 7, 1, 5}, {"bmi2", 7, 1, 8},
        {"avx512f", 7, 1, 16}, {"avx512dq", 7, 1, 17}, {"adx", 7, 1, 19}, {"avx512cd", 7, 1, 28}, {"sha", 7, 1, 29},
        {"avx512bw", 7, 1, 30}, {"avx512vl", 7, 1, 31}, {"avx512vbmi", 7, 2, 1}, {"gfni", 7, 2, 8},
        {"vpclmulqdq", 7, 2, 10}, {"avx512vnni", 7, 2, 11}, {"avx512bitalg", 7, 2, 12}, {"avx512vpopcntdq", 7, 2, 14}};
    u32 k, v;
    next();
    {
        const char *str = intern_str(attr_string());
        (void)loc;
        for (k = 0; k < sizeof feats / sizeof feats[0]; k++)
            if (strcmp(str, feats[k].name) == 0)
                break;
        if (k == sizeof feats / sizeof feats[0]) {
            set_expr(e, ty_int, ir_const(F, IT_I32, 0), 0);
            return;
        }
    }
    if (opt_arch != ARCH_X64 || cur_fn_dev) {
        set_expr(e, ty_int, ir_const(F, IT_I32, 0), 0);
        return;
    }
    {
        u32 sq53_ = ir_const(F, IT_I32, feats[k].reg);
        u32 sq54_ = ir_const(F, IT_I32, 0);
        u32 sq55_ = ir_const(F, IT_I32, feats[k].leaf);
        v = xi_call("mcc_cpuid", IT_I32, sq55_, sq54_, sq53_, 3);
    }
    {
        u32 sq56_ = ir_const(F, IT_I32, 1);
        u32 sq57_ = ir_ins(F, OP_SHR, IT_I32, v, ir_const(F, IT_I32, feats[k].bit));
        v = ir_ins(F, OP_AND, IT_I32, sq57_, sq56_);
    }
    set_expr(e, ty_int, v, 0);
}

static int builtin(Expr *e)
{
    const char *nm = intern_str(tok.v), *b;
    u32 loc = tok.loc;
    Expr a, x;
    Type *ovf_typed = 0;
    int ovf_p = 0;
    if (nm[0] != '_' || nm[1] != '_')
        return 0;
    if (nm[2] == 'a' || nm[2] == 's')
        return atomic_builtin(e, nm);
    if (strcmp(nm, "__func__") == 0 || strcmp(nm, "__FUNCTION__") == 0 || strcmp(nm, "__PRETTY_FUNCTION__") == 0) {
        size_t len = strlen(cur_fn_name) + 1;
        next();
        set_expr(e, type_array(ty_char, len, 1), ir_addr(F, string_sym((const u8 *)cur_fn_name, len), 0), 1);
        return 1;
    }
    if (strncmp(nm, "__builtin_", 10) != 0)
        return 0;
    b = nm + 10;
    if (strncmp(b, "x86_", 4) == 0) {
        x86_intrinsic(e, b + 4, loc);
        return 1;
    }
    if (strcmp(b, "cpu_supports") == 0) {
        cpu_supports(e, loc);
        return 1;
    }
    if (strcmp(b, "cpu_init") == 0) {
        next();
        expect(T_LPAREN);
        expect(T_RPAREN);
        set_expr(e, ty_void, 0, 0);
        return 1;
    }
    if (strcmp(b, "va_start") == 0 || strcmp(b, "va_arg") == 0 || strcmp(b, "va_end") == 0)
        return 0;
    if (strcmp(b, "expect") == 0 || strcmp(b, "expect_with_probability") == 0 || strcmp(b, "assume_aligned") == 0) {
        int keep = b[0] == 'a';
        next();
        expect(T_LPAREN);
        assign_expr(e);
        rvalue(e);
        if (!keep)
            convert(e, ty_long);
        {
            u32 nargs = 0;
            u64 al = 0;
            while (accept(T_COMMA)) {
                assign_expr(&x); /* (evaluated: "__builtin_expect (c, z++)" counts z up) */
                if (keep && !nargs++) {
                    rvalue(&x);
                    if (!ir_is_const(F, x.v, &al))
                        al = 0;
                }
            }
            /* __builtin_assume_aligned(p, a): p, and the assumption that p's low bits are 0 (opt.c, opt_range) */
            if (keep && nargs == 1 && al > 1 && !(al & (al - 1)) && F->cur && F != const_func && type_ir(e->ty) == IT_I64 && cur_fn_chk) {
                /* -fcheck-assume: tested */
                char what[48];
                u32 m = ir_ins(F, OP_AND, IT_I64, e->v, ir_const(F, IT_I64, al - 1));
                u32 c = ir_ins(F, OP_EQ, IT_I32, m, ir_const(F, IT_I64, 0)), ok = ir_new_block(F), fb = ir_new_block(F);
                ir_br(F, c, ok, fb);
                F->cur = fb;
                sprintf(what, "aligned to %lu", (unsigned long)al);
                assume_failed(tok.loc, what);
                ir_jmp(F, ok);
                F->cur = ok;
            } else if (keep && nargs == 1 && al > 1 && !(al & (al - 1)) && F->cur && F != const_func && type_ir(e->ty) == IT_I64 &&
                (opt_level >= 1 || cur_fn_dev || opt_dev_parse || opt_cuda) && !getenv("MCC_NOASSUME")) {
                u32 m = ir_ins(F, OP_AND, IT_I64, e->v, ir_const(F, IT_I64, al - 1));
                u32 c = ir_ins(F, OP_EQ, IT_I32, m, ir_const(F, IT_I64, 0));
                ir_append(F, F->cur, (ir_assumes = 1, ir_raw)(F, OP_ASSUME, IT_VOID, c, 0));
            }
        }
        expect(T_RPAREN);
        return 1;
    }
    if (strcmp(b, "mcc_ldg") == 0) {
        /* CUDA's __ldg(p): *p, from global memory that the kernel only reads (ld.global.nc) */
        Type *t;
        next();
        expect(T_LPAREN);
        assign_expr(e);
        rvalue(e);
        expect(T_RPAREN);
        if (e->ty->kind != TY_PTR)
            error_at(tok.loc, "__builtin_mcc_ldg wants a pointer");
        t = e->ty->base;
        if (cur_fn_dev && type_is_scalar(t) && t->kind != TY_FLOAT16 && t->kind != TY_BF16 && t->kind != TY_LDOUBLE && !(t->kind >= TY_INT128 && t->kind <= TY_UINT128)) {
            u32 v = ir_load(F, type_ir(t), type_mem(t), e->v);
            if (F->ins[v].op == OP_LOAD)
                F->ins[v].flags |= IF_NC;
            set_expr(e, unqual(t), v, 0);
        } else if (cur_fn_dev && (t->kind == TY_FLOAT16 || t->kind == TY_BF16) && !getenv("MCC_NOLDGH")) {
            /* a half: read as any half is (16 bits and a conversion), and that load marked. ufsm's ldx of __half and
               bf16 (every gradient the head and the GN kernels read) had plain ld.global. MCC_NOLDGH: as before. */
            u32 n0 = F->nins, addr = e->v, v;
            set_expr(e, t, e->v, 1);
            rvalue(e);
            for (v = n0; v < F->nins; v++)
                if (F->ins[v].op == OP_LOAD && F->ins[v].a == addr)
                    F->ins[v].flags |= IF_NC;
        } else {
            set_expr(e, t, e->v, 1);
        }
        return 1;
    }
    if (strcmp(b, "mcuda_device") == 0) {
        /* CUDA: is the code being made device code? */
        u32 id = intern_cstr("__mcuda_is_device");
        Sym *ls;
        next();
        expect(T_LPAREN);
        expect(T_RPAREN);
        if (!cur_fn_dev) {
            set_expr(e, ty_int, ir_const(F, IT_I32, 0), 0);
            return 1;
        }
        /* the function may be made for both sides, or put into a host function: each back end answers */
        names_reserve(id);
        ls = gsyms[id];
        if (!ls) {
            ls = new_sym(id, SK_VAR, type_func(ty_int, 0, 0, 0, 0, 0));
            gsyms[id] = ls;
        }
        {
            u32 lo = sym_obj(ls); /* (first: it may move O->syms) */
            O->syms[lo].isdev = 1;
        }
        set_expr(e, ty_int, ir_call(F, IT_I32, ir_addr(F, sym_obj(ls), 0), 0, 0, 0xffffffffU, 0), 0);
        return 1;
    }
    if (strcmp(b, "complex") == 0) {
        Expr im;
        Type *et;
        next();
        expect(T_LPAREN);
        assign_expr(e);
        rvalue(e);
        expect(T_COMMA);
        assign_expr(&im);
        rvalue(&im);
        expect(T_RPAREN);
        et = type_usual(e->ty, im.ty);
        if (!type_is_float(et) || et->kind <= TY_FLOAT16)
            et = ty_double;
        convert(e, et);
        convert(&im, et);
        cx_make(e, type_vector(et, 2, 2), e->v, im.v);
        return 1;
    }
    if (strcmp(b, "convertvector") == 0) {
        Type *vt;
        u32 n, i, tmp;
        next();
        expect(T_LPAREN);
        assign_expr(e);
        rvalue(e);
        expect(T_COMMA);
        vt = type_name();
        expect(T_RPAREN);
        if (VK(e->ty) != 1 || VK(vt) != 1 || e->ty->canon->len != vt->canon->len)
            error_at(loc, "invalid vector conversion");
        vt = vt->canon;
        if (convert_x64(e, vt))
            return 1;
        n = (u32)vt->len;
        tmp = new_temp(vt);
        for (i = 0; i < n; i++) {
            vec_elem(e, i, &a);
            rvalue(&a);
            convert(&a, vt->base);
            vec_put(tmp, vt->base, i, a.v);
        }
        set_expr(e, vt, tmp, 0);
        return 1;
    }
    if (strcmp(b, "shufflevector") == 0) {
        Expr v2;
        Type *et, *rt;
        i64 idx[64];
        u32 n = 0, i, tmp, len;
        next();
        expect(T_LPAREN);
        assign_expr(e);
        rvalue(e);
        expect(T_COMMA);
        assign_expr(&v2);
        rvalue(&v2);
        if (VK(e->ty) != 1 || VK(v2.ty) != 1 || e->ty->canon != v2.ty->canon)
            error_at(loc, "invalid operands to __builtin_shufflevector");
        while (accept(T_COMMA)) {
            if (n >= 64)
                error_at(loc, "too many vector elements");
            idx[n++] = const_int_expr();
        }
        expect(T_RPAREN);
        if (shuffle_x64(e, &v2, idx, n))
            return 1;
        et = e->ty->canon->base;
        len = (u32)e->ty->canon->len;
        rt = type_vector(et, n, 1);
        tmp = new_temp(rt);
        for (i = 0; i < n; i++) {
            if (idx[i] < 0) {
                set_expr(&a, et, type_is_float(et) ? ir_fconst(F, type_ir(et), 0.0) : ir_const(F, type_ir(et), 0), 0);
            } else {
                if (idx[i] >= 2 * (i64)len)
                    error_at(loc, "vector index out of range");
                vec_elem(idx[i] < (i64)len ? e : &v2, (u32)(idx[i] % len), &a);
                rvalue(&a);
            }
            vec_put(tmp, et, i, a.v);
        }
        set_expr(e, rt, tmp, 0);
        return 1;
    }
    if (strcmp(b, "constant_p") == 0) {
        Token *t;
        u32 n;
        u64 c;
        next();
        expect(T_LPAREN);
        n = skim(&t);
        replay(t, n);
        dead_expr(&a);
        {
            u32 saved = F->cur;
            F->cur = 0;
            rvalue(&a);
            dead_close();
            F->cur = saved;
        }
        for (c = 0; c < n && t[c].kind == T_STR; c++)
            ;
        if (n && c == n) {
            set_int(e, ty_int, 1); /* a string literal: its address is a constant, as gcc has it */
        } else if (F->ins[a.v].op == OP_CONST || F->ins[a.v].op == OP_FCONST || !type_is_scalar(a.ty)) {
            c = type_is_scalar(a.ty);
            set_int(e, ty_int, c);
        } else if (F == const_func || !F->cur || !pure_tree(a.v, 0)) {
            set_int(e, ty_int, 0);
        } else {
            /* decided after inlining: evaluate it for real (it has no side effects) */
            replay(t, n);
            assign_expr(&a);
            rvalue(&a);
            set_expr(e, ty_int, ir_ins(F, OP_ISCONST, IT_I32, a.v, 0), 0);
        }
        expect(T_RPAREN);
        return 1;
    }
    if (strcmp(b, "choose_expr") == 0) {
        i64 c;
        next();
        expect(T_LPAREN);
        c = const_int_expr();
        expect(T_COMMA);
        if (c)
            assign_expr(e);
        else
            dead_expr(&x);
        expect(T_COMMA);
        if (c)
            dead_expr(&x);
        else
            assign_expr(e);
        expect(T_RPAREN);
        return 1;
    }
    if (strcmp(b, "types_compatible_p") == 0) {
        Type *t1, *t2;
        next();
        expect(T_LPAREN);
        t1 = type_name();
        expect(T_COMMA);
        t2 = type_name();
        expect(T_RPAREN);
        set_int(e, ty_int, (u64)type_compatible(unqual(t1), unqual(t2)));
        return 1;
    }
    if (strcmp(b, "offsetof") == 0) {
        Type *t;
        u32 v;
        next();
        expect(T_LPAREN);
        t = type_name();
        expect(T_COMMA);
        v = ir_const(F, IT_I64, 0);
        for (;;) {
            Field *f;
            u64 off = 0;
            if (tok.kind != T_IDENT || !type_is_record(t) || !type_complete(t))
                error_at(tok.loc, "invalid member designator");
            f = type_member(t, tok.v, &off);
            if (!f)
                error_at(tok.loc, "no member named '%s'", intern_str(tok.v));
            next();
            v = ir_ins(F, OP_ADD, IT_I64, v, ir_const(F, IT_I64, off));
            t = f->ty;
            while (accept(T_LBRACK)) {
                if (t->kind != TY_ARRAY)
                    error_at(tok.loc, "subscript of a member that is not an array");
                expr(&x);
                rvalue(&x);
                convert(&x, ty_long);
                expect(T_RBRACK);
                t = t->base;
                v = ir_ins(F, OP_ADD, IT_I64, v, ir_ins(F, OP_MUL, IT_I64, x.v, ir_const(F, IT_I64, type_size(t))));
            }
            if (!accept(T_DOT))
                break;
        }
        expect(T_RPAREN);
        set_expr(e, ty_ulong, v, 0);
        return 1;
    }
    if (strcmp(b, "object_size") == 0 || strcmp(b, "dynamic_object_size") == 0) {
        i64 c;
        next();
        expect(T_LPAREN);
        dead_expr(&x);
        expect(T_COMMA);
        c = const_int_expr();
        expect(T_RPAREN);
        set_int(e, ty_ulong, c & 2 ? 0 : ~(u64)0);
        return 1;
    }
    if (strcmp(b, "frame_address") == 0 || strcmp(b, "return_address") == 0) {
        u32 v;
        next();
        expect(T_LPAREN);
        if (const_int_expr() != 0)
            error_at(loc, "only the current frame can be asked for");
        expect(T_RPAREN);
        v = ir_raw(F, OP_FRAMEADDR, IT_I64, b[0] == 'r', 0);
        if (F->cur)
            ir_append(F, F->cur, v);
        set_expr(e, type_ptr(ty_void), v, 0);
        return 1;
    }
    if (strcmp(b, "assume") == 0 || strcmp(b, "unreachable") == 0) {
        /* __builtin_assume(e), C23's [[assume(e)]] (fetch): e holds here, and is not evaluated. It is read into a
           block of its own; where it writes or calls nothing, an OP_ASSUME of its truth stands at that block's end
           (opt.c's range analysis reads it, opt_run takes it out); where it does, or nothing is optimised, the
           block is not come to. __builtin_unreachable() is the assumption of 0. MCC_NOASSUME: none is made. */
        int on = (opt_level >= 1 || cur_fn_dev || opt_dev_parse || opt_cuda) && !getenv("MCC_NOASSUME") && F != const_func;
        int chk = cur_fn_chk && F != const_func && F->cur; /* -fcheck-assume: a test, and nothing is made of it */
        u32 loc = tok.loc;
        Buf text;
        memset(&text, 0, sizeof text);
        if (chk)
            on = 0;
        next();
        expect(T_LPAREN);
        if (b[0] == 'u') {
            expect(T_RPAREN);
            if (F->cur)
                nr_mark(F->cur);
            if (chk) {
                u32 after = ir_new_block(F);
                assume_failed(loc, "unreachable");
                ir_jmp(F, after);
                F->cur = after;
            }
            if (ub_on(SAN_UNREACH)) {
                ub_check(SAN_UNREACH, ir_const(F, IT_I32, 1), 'U', 0, 0, 0, 0, 0, loc);
                on = 0; /* (nothing is concluded from a point the program is checked not to reach) */
            }
            if (on && F->cur)
                ir_append(F, F->cur, (ir_assumes = 1, ir_raw)(F, OP_ASSUME, IT_VOID, ir_const(F, IT_I32, 0), 0));
        } else if (!F->cur || F == const_func) {
            assign_expr(&x);
            expect(T_RPAREN);
        } else {
            u32 pre = F->cur, eb = ir_new_block(F), after = ir_new_block(F), n0, ns0, c, v;
            int impure = 0;
            ir_jmp(F, eb);
            F->cur = eb;
            n0 = F->nins;
            ns0 = F->nslots;
            if (chk)
                spell_rec = &text;
            assign_expr(&x);
            spell_rec = 0;
            rvalue(&x);
            c = to_bool(&x);
            expect(T_RPAREN);
            for (v = n0; v < F->nins && !impure; v++) {
                Ins *i = &F->ins[v];
                if (!i->blk)
                    continue;
                if (i->op == OP_STORE)
                    impure = !(F->ins[i->a].op == OP_SLOT && F->ins[i->a].a >= ns0); /* (a && b keeps its value in a temporary) */
                else if (i->op == OP_CALL)
                    impure = !(i->flags & IF_PURE);
                else if (i->op == OP_MEMCPY || i->op == OP_MEMZERO || i->op == OP_VSTORE || (i->op == OP_XI && (i->flags & XI_EFFECT)))
                    impure = 1;
            }
            if (F->cur) {
                if (on && !impure)
                    ir_append(F, F->cur, (ir_assumes = 1, ir_raw)(F, OP_ASSUME, IT_VOID, c, 0));
                if (chk && !impure) {
                    u32 fb = ir_new_block(F);
                    ir_br(F, c, after, fb);
                    F->cur = fb;
                    buf_u8(&text, 0);
                    assume_failed(loc, (const char *)text.p);
                }
                ir_jmp(F, after);
            }
            F->cur = after;
            free(text.p);
            if (impure || !(on || chk)) {
                F->blk[pre].succ[0] = after;
                F->blk[eb].npreds = 0;
                ir_add_pred(F, after, pre);
                if (impure)
                    warn_at(loc, chk ? "the assumption writes or calls something: it is not evaluated, and not tested"
                                     : "the assumption writes or calls something: it is not evaluated, and ignored");
            }
        }
        set_expr(e, ty_void, 0, 0);
        return 1;
    }
    if (strcmp(b, "prefetch") == 0) {
        next();
        expect(T_LPAREN);
        while (tok.kind != T_RPAREN) {
            assign_expr(&x); /* (evaluated: "__builtin_prefetch (q = p)" assigns) */
            if (!accept(T_COMMA))
                break;
        }
        expect(T_RPAREN);
        set_expr(e, ty_void, 0, 0);
        return 1;
    }
    {
        /* clz ctz ffs popcount bswap, with l/ll or a width for a suffix */
        static const char *const bits[] = {"clz", "ctz", "ffs", "popcount", "bswap", 0};
        int k;
        for (k = 0; bits[k]; k++) {
            size_t n = strlen(bits[k]);
            const char *suf = b + n;
            int wide, op, it, generic = 0, narrow = 0, has_zero = 0;
            Type *at;
            Expr zv;
            u32 v;
            if (strncmp(b, bits[k], n) != 0)
                continue;
            if (k == 4) {
                if (strcmp(suf, "16") && strcmp(suf, "32") && strcmp(suf, "64"))
                    continue;
                wide = suf[0] == '6';
            } else if (strcmp(suf, "g") == 0 && k != 2) {
                generic = 1; /* C23's stdbit.h is built on these: the operand's own type decides the width */
                wide = 0;
            } else {
                if (suf[0] && strcmp(suf, "l") && strcmp(suf, "ll"))
                    continue;
                wide = suf[0] == 'l';
            }
            next();
            expect(T_LPAREN);
            assign_expr(&a);
            rvalue(&a);
            if (generic) {
                if (!type_is_int(a.ty) || type_is_128(a.ty))
                    error_at(loc, "the operand must be an integer of at most 64 bits");
                wide = type_size(a.ty) == 8;
                narrow = type_size(a.ty) < 4 ? 32 - (int)type_size(a.ty) * 8 : 0;
                if (narrow)
                    convert(&a, type_size(a.ty) == 1 ? ty_uchar : ty_ushort); /* zeros above */
                if (k != 3 && accept(T_COMMA)) {
                    /* the result for 0 */
                    assign_expr(&zv);
                    rvalue(&zv);
                    convert(&zv, ty_int);
                    has_zero = 1;
                }
            }
            expect(T_RPAREN);
            at = wide ? ty_ulong : ty_uint;
            it = wide ? IT_I64 : IT_I32;
            convert(&a, at);
            op = k == 0 ? OP_CLZ : k == 3 ? OP_POPCNT : k == 4 ? OP_BSWAP : OP_CTZ;
            if (k <= 1 && !has_zero && ub_on(SAN_BUILTIN))
                ub_check(SAN_BUILTIN, ir_ins(F, OP_EQ, IT_I32, a.v, ir_const(F, it, 0)), 'C', 0, at, (u64)k, a.v, 0, loc);
            if (k == 3 && F->ins[a.v].op != OP_CONST && !(opt_arch == ARCH_X64 && opt_x64_popcnt && !cur_fn_dev && !opt_cuda)) {
                /* no instruction counts bits in a general register (x86-64 with -mpopcnt has one: OP_POPCNT stays) */
                u64 m1 = 0x5555555555555555UL, m2 = 0x3333333333333333UL, m4 = 0x0f0f0f0f0f0f0f0fUL;
                u32 x = a.v;
#define C(c) ir_const(F, it, wide ? (c) : (u64)(u32)(c))
                x = ir_ins(F, OP_SUB, it, x, ir_ins(F, OP_AND, it, ir_ins(F, OP_SHR, it, x, C(1)), C(m1)));
                {
                    u32 sq58_ = C(m2);
                    u32 sq59_ = ir_ins(F, OP_SHR, it, x, C(2));
                    u32 sq60_ = ir_ins(F, OP_AND, it, sq59_, sq58_);
                    u32 sq61_ = ir_ins(F, OP_AND, it, x, C(m2));
                    x = ir_ins(F, OP_ADD, it, sq61_, sq60_);
                }
                x = ir_ins(F, OP_AND, it, ir_ins(F, OP_ADD, it, x, ir_ins(F, OP_SHR, it, x, C(4))), C(m4));
                x = ir_ins(F, OP_SHR, it, ir_ins(F, OP_MUL, it, x, C(0x0101010101010101UL)), C(wide ? 56 : 24));
#undef C
                v = x;
            } else
                v = ir_ins(F, op, it, a.v, 0);
            if (k == 2) {
                /* ffs: one more than ctz, and 0 for 0 */
                u64 c;
                u32 sq62_ = ir_ins(F, OP_ADD, it, v, ir_const(F, it, 1));
                u32 sq63_ = ir_ins(F, OP_NE, IT_I32, a.v, ir_const(F, it, 0));
                u32 sel = ir_raw(F, OP_SELECT, it, sq63_, sq62_);
                {
                    u32 z0 = ir_const(F, it, 0);
                    F->ins[sel].c = z0;
                }
                if (ir_is_const(F, a.v, &c))
                    v = c ? F->ins[sel].b : F->ins[sel].c;
                else {
                    if (F->cur)
                        ir_append(F, F->cur, sel);
                    v = sel;
                }
            }
            if (narrow && k == 0)
                v = ir_ins(F, OP_SUB, it, v, ir_const(F, it, (u64)narrow));
            if (has_zero) {
                u32 slot, tb = ir_new_block(F), eb = ir_new_block(F), end = ir_new_block(F);
                if (wide)
                    v = ir_ins(F, OP_TRUNC, IT_I32, v, 0);
                slot = new_temp(ty_int);
                ir_br(F, ir_ins(F, OP_NE, IT_I32, a.v, ir_const(F, it, 0)), tb, eb);
                F->cur = tb;
                store_val(ty_int, slot, v);
                ir_jmp(F, end);
                F->cur = eb;
                store_val(ty_int, slot, zv.v);
                ir_jmp(F, end);
                F->cur = end;
                set_expr(e, ty_int, load_val(ty_int, slot), 0);
                return 1;
            }
            set_expr(e, at, v, 0);
            e->konst = a.konst;
            if (k == 4) {
                if (suf[0] == '1') {
                    e->v = ir_ins(F, OP_SHR, IT_I32, e->v, ir_const(F, IT_I32, 16));
                    e->ty = ty_ushort;
                }
            } else {
                convert(e, ty_int);
            }
            return 1;
        }
    }
    {
        /* The classification and comparison of floating-point values, which <math.h> is written with (glibc's
           isnan, isgreater ... are these): of the operand's own type; with an f or l for a suffix, of that type.
           The operand is evaluated once. A comparison here raises nothing for a quiet NaN on x86-64 or arm64 as
           the ordinary one is compiled, so the two are one. */
        static const char *const cls[] = {"isnan", "isinf", "isfinite", "isnormal", "signbit", "isinf_sign", "finite",
                                          "fpclassify", "issignaling", 0};
        static const char *const cmp[] = {"isgreater", "isgreaterequal", "isless", "islessequal", "islessgreater",
                                          "isunordered", "iseqsig", 0};
        size_t bl = strlen(b);
        int k, which = -1, suffix = 0;
        for (k = 0; cls[k] && which < 0; k++) {
            size_t n = strlen(cls[k]);
            if (strncmp(b, cls[k], n) == 0 && (bl == n || (bl == n + 1 && k != 7 && (b[n] == 'f' || b[n] == 'l')))) {
                which = k;
                suffix = b[n];
            }
        }
        if (which >= 0) {
            Expr cv[5];
            u32 v, r, pinf, ninf, nan, inf, fin, norm, mn;
            int it;
            next();
            expect(T_LPAREN);
            for (k = 0; which == 7 && k < 5; k++) {
                assign_expr(&cv[k]);
                rvalue(&cv[k]);
                convert(&cv[k], ty_int);
                expect(T_COMMA);
            }
            assign_expr(&a);
            rvalue(&a);
            expect(T_RPAREN);
            if (!type_is_arith(a.ty) || VK(a.ty))
                error_at(loc, "the operand of __builtin_%s must be a real number", b);
            if (suffix == 'f')
                convert(&a, ty_float);
            else if (suffix == 'l')
                convert(&a, ty_ldouble);
            else if (a.ty->kind != TY_FLOAT && a.ty->kind != TY_DOUBLE && a.ty->kind != TY_LDOUBLE)
                convert(&a, ty_double);
            it = type_ir(a.ty);
            v = a.v;
            /* (the infinities and the least normal number, by their bits) */
            pinf = ir_fconst_bits(F, it, it == IT_F32 ? 0x7f800000u : (u64)0x7ff0 << 48);
            ninf = ir_fconst_bits(F, it, it == IT_F32 ? 0xff800000u : (u64)0xfff0 << 48);
            mn = ir_fconst_bits(F, it, it == IT_F32 ? 0x00800000u : (u64)0x0010 << 48);
            nan = ir_ins(F, OP_FNE, IT_I32, v, v);
            inf = ir_ins(F, OP_OR, IT_I32, ir_ins(F, OP_FEQ, IT_I32, v, pinf), ir_ins(F, OP_FEQ, IT_I32, v, ninf));
            fin = ir_ins(F, OP_AND, IT_I32, ir_ins(F, OP_FLT, IT_I32, v, pinf), ir_ins(F, OP_FGT, IT_I32, v, ninf));
            norm = ir_ins(F, OP_OR, IT_I32, ir_ins(F, OP_FGE, IT_I32, v, mn),
                          ir_ins(F, OP_FLE, IT_I32, v, ir_fconst_bits(F, it, it == IT_F32 ? 0x80800000u : (u64)0x8010 << 48)));
            norm = ir_ins(F, OP_AND, IT_I32, fin, norm);
            switch (which) {
            case 0: r = nan; break;
            case 1: r = inf; break;
            case 2: case 6: r = fin; break;
            case 3: r = norm; break;
            case 4: {
                /* the sign as it is stored, a NaN's or a zero's too */
                Type *bt = it == IT_F32 ? ty_int : ty_long;
                u32 slot = new_temp(a.ty), bits;
                store_val(a.ty, slot, v);
                bits = load_val(bt, slot);
                r = ir_ins(F, OP_SLT, IT_I32, bits, ir_const(F, type_ir(bt), 0));
                break;
            }
            case 5:
                r = ir_ins(F, OP_SUB, IT_I32, ir_ins(F, OP_FEQ, IT_I32, v, pinf), ir_ins(F, OP_FEQ, IT_I32, v, ninf));
                break;
            case 8: {
                /* a NaN whose first bit of the fraction is clear */
                Type *bt = it == IT_F32 ? ty_int : ty_long;
                int bi = type_ir(bt);
                u32 slot = new_temp(a.ty), bits;
                store_val(a.ty, slot, v);
                bits = load_val(bt, slot);
                bits = ir_ins(F, OP_AND, bi, bits, ir_const(F, bi, it == IT_F32 ? 0x00400000u : (u64)0x0008 << 48));
                r = ir_ins(F, OP_AND, IT_I32, nan, ir_ins(F, OP_EQ, IT_I32, bits, ir_const(F, bi, 0)));
                break;
            }
            default: {
                /* fpclassify (nan, infinite, normal, subnormal, zero, x): the one of the five that x is */
                u32 slot = new_temp(ty_int), zero = ir_ins(F, OP_FEQ, IT_I32, v, ir_fconst_bits(F, it, 0));
                u32 pick[4], vals[5], j;
                pick[0] = nan;
                pick[1] = inf;
                pick[2] = norm;
                pick[3] = zero;
                vals[0] = cv[0].v;
                vals[1] = cv[1].v;
                vals[2] = cv[2].v;
                vals[3] = cv[4].v;
                vals[4] = cv[3].v;
                if (F->cur) {
                    u32 end = ir_new_block(F);
                    for (j = 0; j < 4; j++) {
                        u32 tb = ir_new_block(F), eb = ir_new_block(F);
                        ir_br(F, pick[j], tb, eb);
                        F->cur = tb;
                        store_val(ty_int, slot, vals[j]);
                        ir_jmp(F, end);
                        F->cur = eb;
                    }
                    store_val(ty_int, slot, vals[4]);
                    ir_jmp(F, end);
                    F->cur = end;
                }
                r = load_val(ty_int, slot);
                break;
            }
            }
            set_expr(e, ty_int, r, 0);
            return 1;
        }
        for (k = 0; cmp[k] && which < 0; k++)
            if (strcmp(b, cmp[k]) == 0)
                which = k;
        if (which >= 0) {
            Type *t;
            u32 r;
            next();
            expect(T_LPAREN);
            assign_expr(&a);
            rvalue(&a);
            expect(T_COMMA);
            assign_expr(&x);
            rvalue(&x);
            expect(T_RPAREN);
            if (!type_is_arith(a.ty) || !type_is_arith(x.ty) || VK(a.ty) || VK(x.ty))
                error_at(loc, "the operands of __builtin_%s must be real numbers", b);
            t = type_usual(a.ty, x.ty);
            if (t->kind != TY_FLOAT && t->kind != TY_DOUBLE && t->kind != TY_LDOUBLE)
                t = ty_double;
            convert(&a, t);
            convert(&x, t);
            switch (which) {
            case 0: r = ir_ins(F, OP_FGT, IT_I32, a.v, x.v); break;
            case 1: r = ir_ins(F, OP_FGE, IT_I32, a.v, x.v); break;
            case 2: r = ir_ins(F, OP_FLT, IT_I32, a.v, x.v); break;
            case 3: r = ir_ins(F, OP_FLE, IT_I32, a.v, x.v); break;
            case 4:
                r = ir_ins(F, OP_OR, IT_I32, ir_ins(F, OP_FLT, IT_I32, a.v, x.v), ir_ins(F, OP_FGT, IT_I32, a.v, x.v));
                break;
            case 6: r = ir_ins(F, OP_FEQ, IT_I32, a.v, x.v); break;
            default:
                r = ir_ins(F, OP_OR, IT_I32, ir_ins(F, OP_FNE, IT_I32, a.v, a.v), ir_ins(F, OP_FNE, IT_I32, x.v, x.v));
                break;
            }
            set_expr(e, ty_int, r, 0);
            return 1;
        }
    }
    if (strncmp(b, "clrsb", 5) == 0 && (!b[5] || strcmp(b + 5, "l") == 0 || strcmp(b + 5, "ll") == 0)) {
        /* the copies of the sign bit under it: the zeros that lead x ^ (x >> (bits - 1)), less one */
        int wide = b[5] == 'l', it = wide ? IT_I64 : IT_I32;
        u32 y, n, sel;
        next();
        expect(T_LPAREN);
        assign_expr(&a);
        rvalue(&a);
        expect(T_RPAREN);
        convert(&a, wide ? ty_long : ty_int);
        y = ir_ins(F, OP_XOR, it, a.v, ir_ins(F, OP_SAR, it, a.v, ir_const(F, it, wide ? 63 : 31)));
        /* (y has its top bit clear: 2y + 1 is never 0 and has one leading zero fewer) */
        n = ir_ins(F, OP_CLZ, it, ir_ins(F, OP_OR, it, ir_ins(F, OP_SHL, it, y, ir_const(F, it, 1)), ir_const(F, it, 1)), 0);
        sel = n;
        set_expr(e, wide ? ty_ulong : ty_uint, sel, 0);
        convert(e, ty_int);
        return 1;
    }
    if (strncmp(b, "__", 2) == 0 && strlen(b) > 6 && strlen(b) < 24 && strcmp(b + strlen(b) - 4, "_chk") == 0) {
        /* __builtin___memcpy_chk (d, s, n, size of d) and the like: the checked forms of the library's functions that
           fortified headers call. No check is made here: the call is the plain function's, without the arguments
           that say how large the object is (and, for the printf family, the flag) */
        static const struct { const char *n; u8 first, drop; } chk[] = {
            {"memcpy", 3, 1}, {"memmove", 3, 1}, {"memset", 3, 1}, {"mempcpy", 3, 1}, {"strcpy", 2, 1}, {"stpcpy", 2, 1},
            {"strncpy", 3, 1}, {"strcat", 2, 1}, {"strncat", 3, 1}, {"sprintf", 1, 2}, {"vsprintf", 1, 2},
            {"snprintf", 2, 2}, {"vsnprintf", 2, 2}, {"printf", 0, 1}, {"vprintf", 0, 1}, {"fprintf", 1, 1},
            {"vfprintf", 1, 1}, {0, 0, 0}};
        char plain[40];
        size_t pl = strlen(b) - 6;
        int k;
        memcpy(plain, "__builtin_", 10);
        memcpy(plain + 10, b + 2, pl);
        plain[10 + pl] = 0;
        for (k = 0; chk[k].n && strcmp(plain + 10, chk[k].n) != 0; k++)
            ;
        if (chk[k].n && peek()->kind == T_LPAREN) {
            static const Token lp = {T_LPAREN, 0, 0, 0, 0}, rp = {T_RPAREN, 0, 0, 0, 0}, cm = {T_COMMA, 0, 0, 0, 0};
            Token *out = 0, *at, idt = tok;
            u32 n = 0, cap = 0, na = 0, j, an;
            idt.v = intern_cstr(plain);
            next();
            next();
#define PUT(t) do { if (n == cap) { cap = cap ? cap * 2 : 64; out = (Token *)xrealloc(out, cap * sizeof(Token)); } out[n++] = (t); } while (0)
            PUT(idt);
            PUT(lp);
            while (tok.kind != T_RPAREN) {
                an = skim(&at);
                if (na < chk[k].first || na >= (u32)chk[k].first + chk[k].drop) {
                    if (n > 2)
                        PUT(cm);
                    for (j = 0; j < an; j++)
                        PUT(at[j]);
                }
                na++;
                if (!accept(T_COMMA))
                    break;
            }
            if (tok.kind != T_RPAREN)
                error_at(tok.loc, "expected ')'");
            next();
            PUT(rp);
#undef PUT
            replay(out, n);
            free(out);
            return builtin(e);
        }
    }
    if (strcmp(b, "trap") == 0) {
        /* ends the program abnormally: abort does. Device code: the PTX instruction trap (mcuda_device.h's
           __mcuda_trap), which ends the kernel and with it the context: the launch fails (error 719) and nothing
           on the card can be read afterwards. */
        tok.v = intern_cstr("abort");
        if (cur_fn_dev && lookup(intern_cstr("__mcuda_trap")))
            tok.v = intern_cstr("__mcuda_trap");
        if (!lookup(tok.v))
            implicit_func(tok.v, ty_void);
        return 0;
    }
    if (strcmp(b, "LINE") == 0 || strcmp(b, "FILE") == 0 || strcmp(b, "FUNCTION") == 0) {
        const char *file;
        u32 line, col;
        loc_decode(loc, &file, &line, &col);
        next();
        expect(T_LPAREN);
        expect(T_RPAREN);
        if (b[0] == 'L') {
            set_int(e, ty_int, line);
        } else {
            const char *str = b[1] == 'I' ? file : cur_fn_name;
            size_t len = strlen(str) + 1;
            set_expr(e, type_array(ty_char, len, 1), ir_addr(F, string_sym((const u8 *)str, len), 0), 1);
        }
        return 1;
    }
    if (strcmp(b, "classify_type") == 0) {
        /* gcc's number for the kind of type of the operand, which is not evaluated (as <typeclass.h> has them) */
        Type *t;
        u32 saved = F->cur;
        int c;
        next();
        expect(T_LPAREN);
        F->cur = 0;
        if (is_typename(&tok)) {
            t = type_name();
        } else {
            assign_expr(&a);
            t = a.ty;
        }
        dead_close();
        F->cur = saved;
        expect(T_RPAREN);
        t = unqual(t);
        c = t->kind == TY_VOID ? 0 : VK(t) == 2 ? 9 : VK(t) == 1 ? 19 : type_is_int(t) ? 1 : type_is_float(t) ? 8
          : t->kind == TY_PTR || t->kind == TY_ARRAY || t->kind == TY_FUNC ? 5 : t->kind == TY_STRUCT ? 12
          : t->kind == TY_UNION ? 13 : -1;
        set_int(e, ty_int, (u64)(i64)c);
        return 1;
    }
    if (strcmp(b, "speculation_safe_value") == 0) {
        next();
        expect(T_LPAREN);
        assign_expr(e);
        rvalue(e);
        if (accept(T_COMMA)) {
            assign_expr(&a);
            rvalue(&a);
        }
        expect(T_RPAREN);
        return 1;
    }
    if (strcmp(b, "nan") == 0 || strcmp(b, "nanf") == 0 || strcmp(b, "inf") == 0 || strcmp(b, "inff") == 0 ||
        strcmp(b, "huge_val") == 0 || strcmp(b, "huge_valf") == 0 || strcmp(b, "nanl") == 0 || strcmp(b, "infl") == 0 ||
        strcmp(b, "huge_vall") == 0 || strcmp(b, "nans") == 0 || strcmp(b, "nansf") == 0 || strcmp(b, "nansl") == 0) {
        /* values no constant in the language's own notation gives (a signalling NaN is given as a quiet one) */
        double val;
        u64 infbits = (u64)0x7ff << 52;
        size_t bn = strlen(b);
        Type *ft = b[bn - 1] == 'f' && strcmp(b, "inf") != 0 ? ty_float
                 : b[bn - 1] == 'l' && strcmp(b, "huge_val") != 0 ? ty_ldouble : ty_double;
        memcpy(&val, &infbits, sizeof val); /* (by its bits: not big * big in the compiler's own arithmetic) */
        if (b[0] == 'n') {
            /* the quiet NaN with the sign clear, as gcc and clang make it (0 / 0 on x86-64 is the negative one, and
               no comparison tells the two apart, so its sign cannot be tested for) */
            u64 bits = (u64)0x7ff8 << 48;
            memcpy(&val, &bits, sizeof val);
        }
        next();
        expect(T_LPAREN);
        while (tok.kind == T_STR)
            next();
        expect(T_RPAREN);
        set_expr(e, ft, ir_fconst(F, type_ir(ft), val), 0);
        return 1;
    }
    if (strcmp(b, "extract_return_addr") == 0 || strcmp(b, "frob_return_addr") == 0) {
        next();
        expect(T_LPAREN);
        assign_expr(e);
        rvalue(e);
        expect(T_RPAREN);
        return 1;
    }
    {
        /* [s|u](add|sub|mul)[l|ll]_overflow: the operands are first of that type; (add|sub|mul)_overflow_p: the third
           operand gives the type by being of it, and nothing is stored */
        const char *q = b;
        if ((q[0] == 's' || q[0] == 'u') && (strncmp(q + 1, "add", 3) == 0 || strncmp(q + 1, "sub", 3) == 0 || strncmp(q + 1, "mul", 3) == 0))
            q++;
        ovf_typed = 0;
        ovf_p = 0;
        if (strncmp(q, "add", 3) == 0 || strncmp(q, "sub", 3) == 0 || strncmp(q, "mul", 3) == 0) {
            const char *r3 = q + 3;
            int wide = 0;
            if (q != b && r3[0] == 'l') {
                wide = 1;
                r3 += r3[1] == 'l' ? 2 : 1;
            }
            if (strcmp(r3, "_overflow") == 0 || (q == b && strcmp(r3, "_overflow_p") == 0)) {
                ovf_p = r3[9] != 0;
                if (q != b)
                    ovf_typed = b[0] == 's' ? (wide ? ty_long : ty_int) : (wide ? ty_ulong : ty_uint);
                b = q[0] == 'a' ? "add_overflow" : q[0] == 's' ? "sub_overflow" : "mul_overflow";
            }
        }
    }
    if (strcmp(b, "add_overflow") == 0 || strcmp(b, "sub_overflow") == 0 || strcmp(b, "mul_overflow") == 0) {
        /* The exact result as a 128-bit number (hi, lo): each operand is
           widened with its own sign, and the sum, difference or product of
           two such numbers always fits. It overflows the type it is stored
           in if truncating it there changes its value. */
        Expr r;
        Type *t;
        u32 al, bl, ah, bh, lo, hi, zero = ir_const(F, IT_I64, 0), s, ov, bits;
        int op = b[0];
        next();
        expect(T_LPAREN);
        assign_expr(&a);
        rvalue(&a);
        expect(T_COMMA);
        assign_expr(&x);
        rvalue(&x);
        expect(T_COMMA);
        assign_expr(&r);
        rvalue(&r);
        expect(T_RPAREN);
        if (ovf_typed && type_is_int(a.ty) && type_is_int(x.ty)) {
            convert(&a, ovf_typed);
            convert(&x, ovf_typed);
        }
        if (!type_is_int(a.ty) || !type_is_int(x.ty) || type_is_128(a.ty) || type_is_128(x.ty) ||
            (ovf_p ? !type_is_int(r.ty) || type_is_128(r.ty)
                   : r.ty->kind != TY_PTR || !type_is_int(r.ty->base) || type_is_128(r.ty->base)))
            error_at(loc, "unsupported operands of an overflow builtin");
        t = ovf_p ? r.ty : r.ty->base;
        al = type_ir(a.ty) == IT_I64 ? a.v : ir_ins(F, type_is_unsigned(a.ty) ? OP_ZEXT32 : OP_SEXT32, IT_I64, a.v, 0);
        bl = type_ir(x.ty) == IT_I64 ? x.v : ir_ins(F, type_is_unsigned(x.ty) ? OP_ZEXT32 : OP_SEXT32, IT_I64, x.v, 0);
        ah = type_is_unsigned(a.ty) ? zero : ir_ins(F, OP_SAR, IT_I64, al, ir_const(F, IT_I64, 63));
        bh = type_is_unsigned(x.ty) ? zero : ir_ins(F, OP_SAR, IT_I64, bl, ir_const(F, IT_I64, 63));
        if (op == 'a') {
            lo = ir_ins(F, OP_ADD, IT_I64, al, bl);
            {
                u32 sq64_ = ir_ins(F, OP_ZEXT32, IT_I64, ir_ins(F, OP_ULT, IT_I32, lo, al), 0);
                u32 sq65_ = ir_ins(F, OP_ADD, IT_I64, ah, bh);
                hi = ir_ins(F, OP_ADD, IT_I64, sq65_, sq64_);
            }
        } else if (op == 's') {
            lo = ir_ins(F, OP_SUB, IT_I64, al, bl);
            {
                u32 sq66_ = ir_ins(F, OP_ZEXT32, IT_I64, ir_ins(F, OP_ULT, IT_I32, al, bl), 0);
                u32 sq67_ = ir_ins(F, OP_SUB, IT_I64, ah, bh);
                hi = ir_ins(F, OP_SUB, IT_I64, sq67_, sq66_);
            }
        } else {
            lo = ir_ins(F, OP_MUL, IT_I64, al, bl);
            hi = ir_ins(F, OP_UMULH, IT_I64, al, bl);
            hi = ir_ins(F, OP_SUB, IT_I64, hi, ir_ins(F, OP_AND, IT_I64, ah, bl));
            hi = ir_ins(F, OP_SUB, IT_I64, hi, ir_ins(F, OP_AND, IT_I64, bh, al));
        }
        bits = (u32)type_size(t) * 8;
        if (t->kind == TY_BOOL)
            bits = 1;
        s = type_ir(t) == IT_I64 ? lo : ir_ins(F, OP_TRUNC, IT_I32, lo, 0);
        if (t->kind == TY_BOOL)
            s = ir_ins(F, OP_AND, IT_I32, s, ir_const(F, IT_I32, 1));
        if (!ovf_p)
            ir_store(F, type_mem(t), r.v, s);
        if (type_is_unsigned(t) || t->kind == TY_BOOL) {
            ov = ir_ins(F, OP_NE, IT_I32, hi, zero);
            if (bits < 64)
                ov = ir_ins(F, OP_OR, IT_I32, ov,
                            ir_ins(F, OP_NE, IT_I32, ir_ins(F, OP_SHR, IT_I64, lo, ir_const(F, IT_I64, bits)), zero));
        } else {
            s = lo;
            if (bits < 64) {
                s = ir_ins(F, OP_SHL, IT_I64, lo, ir_const(F, IT_I64, 64 - bits));
                s = ir_ins(F, OP_SAR, IT_I64, s, ir_const(F, IT_I64, 64 - bits));
            }
            {
                u32 sq68_ = ir_ins(F, OP_NE, IT_I32, hi, ir_ins(F, OP_SAR, IT_I64, s, ir_const(F, IT_I64, 63)));
                u32 sq69_ = ir_ins(F, OP_NE, IT_I32, lo, s);
                ov = ir_ins(F, OP_OR, IT_I32, sq69_, sq68_);
            }
        }
        set_expr(e, ty_int, ov, 0);
        return 1;
    }
    if (strcmp(b, "va_copy") == 0) {
        next();
        expect(T_LPAREN);
        assign_expr(&a);
        if (opt_arch != ARCH_X64)
            need_lvalue(&a);
        expect(T_COMMA);
        assign_expr(&x);
        rvalue(&x);
        expect(T_RPAREN);
        if (opt_arch == ARCH_X64) {
            rvalue(&a); /* both are the addresses of records of 24 bytes */
            emit_mem(OP_MEMCPY, a.v, x.v, 24, 8);
        } else if (type_is_record(x.ty))
            emit_mem(OP_MEMCPY, a.v, x.v, type_size(x.ty), type_align(x.ty));
        else
            ir_store(F, M_64, a.v, x.v);
        set_expr(e, ty_void, 0, 0);
        return 1;
    }
    if (strcmp(b, "alloca") == 0 || strcmp(b, "alloca_uninitialized") == 0) {
        u32 arg;
        next();
        expect(T_LPAREN);
        assign_expr(&x);
        rvalue(&x);
        convert(&x, ty_ulong);
        expect(T_RPAREN);
        arg = x.v;
        set_expr(e, type_ptr(ty_void), F->cur ? ir_call(F, IT_I64, ir_const(F, IT_I64, 0), &arg, 1, 1, IF_ALLOCA) : arg, 0);
        return 1;
    }
    {
        /* the rest are functions: library ones under another name, or
           ones the code generator has to supply */
        static const char *const lib[] = {"memcpy", "memmove", "memset", "memchr", "strcpy", "strncpy", "strcat",
                                          "strncat", "strchr", "strrchr", "strstr", "malloc", "calloc", "realloc",
                                          "aligned_alloc", "strdup", "strndup", "stpcpy", "stpncpy", "mempcpy", "index",
                                          "rindex", "strpbrk", 0};
        static const char *const libint[] = {"memcmp", "strcmp", "strncmp", "abs", "printf", "sprintf", "snprintf",
                                             "vsnprintf", "puts", "putchar", "abort", "free", "exit", "bcmp", "fputs",
                                             "fputc", "putc", "fprintf", "vprintf", "vfprintf", "vsprintf", "toupper",
                                             "tolower", "isalnum", "isalpha", "isblank", "iscntrl", "isdigit", "isgraph",
                                             "islower", "isprint", "ispunct", "isspace", "isupper", "isxdigit",
                                             "strcasecmp", "strncasecmp", "bzero", "_exit", "_Exit", 0};
        static const char *const liblong[] = {"labs", "llabs", "strspn", "strcspn", "strnlen", "fwrite", 0};
        int k;
        if (strcmp(b, "parity") == 0 || strcmp(b, "parityl") == 0 || strcmp(b, "parityll") == 0) {
            /* the count of the bits that are set, odd or even */
            tok.v = intern_cstr(b[6] ? "__builtin_popcountl" : "__builtin_popcount");
            if (!builtin(e))
                return 0;
            e->v = ir_ins(F, OP_AND, IT_I32, e->v, ir_const(F, IT_I32, 1));
            return 1;
        }
        for (k = 0; liblong[k]; k++)
            if (strcmp(b, liblong[k]) == 0) {
                tok.v = intern_cstr(b);
                if (!lookup(tok.v))
                    implicit_func(tok.v, b[0] == 'l' ? ty_long : ty_ulong);
                return 0;
            }
        for (k = 0; lib[k]; k++)
            if (strcmp(b, lib[k]) == 0) {
                tok.v = intern_cstr(b);
                if (!lookup(tok.v))
                    implicit_func(tok.v, type_ptr(ty_void));
                return 0;
            }
        for (k = 0; libint[k]; k++)
            if (strcmp(b, libint[k]) == 0) {
                /* declared by being a builtin, as the ones above: "__builtin_abort ()" needs no <stdlib.h> */
                tok.v = intern_cstr(b);
                if (!lookup(tok.v))
                    implicit_func(tok.v, strcmp(b, "abort") == 0 || strcmp(b, "free") == 0 || strcmp(b, "exit") == 0 ||
                                             strcmp(b, "bzero") == 0 || strcmp(b, "_exit") == 0 || strcmp(b, "_Exit") == 0
                                             ? ty_void : ty_int);
                return 0;
            }
        if (strcmp(b, "strlen") == 0) {
            tok.v = intern_cstr(b);
            if (!lookup(tok.v))
                implicit_func(tok.v, ty_ulong);
            return 0;
        }
        {
            /* the mathematical library under its builtin names: sqrt, sqrtf and the like */
            static const char *const m1[] = {"rint", "nearbyint", "round", "trunc", "floor", "ceil", "sqrt", "fabs", "sin",
                                             "cos", "tan", "asin", "acos", "atan", "sinh", "cosh", "tanh", "exp", "exp2",
                                             "expm1", "log", "log2", "log10", "log1p", "cbrt", "erf", "erfc", "lgamma",
                                             "tgamma", "logb", 0};
            static const char *const m2[] = {"pow", "fmod", "fmin", "fmax", "copysign", "atan2", "hypot", "remainder", "fdim",
                                             "nextafter", 0};
            /* (what they return and take besides a number: 'l' return a long, 'i' an int; 'n' take an int too, 'L' a
               long, 'p' a pointer to an int, 'P' to a number) */
            static const struct { const char *n; char k; } m3[] = {
                {"lrint", 'l'}, {"llrint", 'l'}, {"lround", 'l'}, {"llround", 'l'}, {"ilogb", 'i'}, {"scalbn", 'n'},
                {"ldexp", 'n'}, {"scalbln", 'L'}, {"frexp", 'p'}, {"modf", 'P'}, {"asinh", 0}, {"acosh", 0},
                {"atanh", 0}, {"exp10", 0}, {0, 0}};
            char dn[32];
            size_t bl = strlen(b);
            int isf = 0, np = 0, pass, kind = 0;
            /* long double is double: sqrtl is sqrt (after the names as they are: ceil and ceilf end in l and f too) */
            for (pass = 0; pass < 3 && !np && bl < sizeof dn - 1; pass++) {
                size_t dl = bl - (pass ? 1 : 0);
                if (pass && (bl < 2 || b[bl - 1] != (pass == 1 ? 'f' : 'l')))
                    continue;
                isf = pass == 1;
                memcpy(dn, b, dl);
                dn[dl] = 0;
                for (k = 0; m1[k] && !np; k++)
                    if (strcmp(dn, m1[k]) == 0)
                        np = 1;
                for (k = 0; m2[k] && !np; k++)
                    if (strcmp(dn, m2[k]) == 0)
                        np = 2;
                if (strcmp(dn, "fma") == 0)
                    np = 3;
                for (k = 0; m3[k].n && !np; k++)
                    if (strcmp(dn, m3[k].n) == 0) {
                        np = 1;
                        kind = m3[k].k;
                    }
            }
            if (np) {
                u32 name;
                if (isf)
                    strcat(dn, "f");
                name = intern_cstr(dn);
                tok.v = name;
                if (!lookup(name)) {
                    Type *ft = isf ? ty_float : ty_double;
                    Type *rt = kind == 'l' ? ty_long : kind == 'i' ? ty_int : ft;
                    Type **ps = (Type **)arena_alloc(&A, 3 * sizeof(Type *));
                    Sym *fs = implicit_func(name, rt);
                    ps[0] = ps[1] = ps[2] = ft;
                    if (kind == 'n' || kind == 'L' || kind == 'p' || kind == 'P') {
                        ps[1] = kind == 'n' ? ty_int : kind == 'L' ? ty_long : type_ptr(kind == 'p' ? ty_int : ft);
                        np = 2;
                    }
                    if (fs->ty->oldstyle)
                        fs->ty = type_func(rt, ps, 0, (u32)np, 0, 0);
                }
                return 0;
            }
        }
        if (opt_cxx)
            error_at(tok.loc, "'%s' is not declared", intern_str(tok.v));
        names_reserve(tok.v);
        if (!lookup(tok.v) && !gsyms[tok.v])
            implicit_call(tok.loc, tok.v); /* a builtin mcc does not know: an undeclared int __builtin_NAME() */
        implicit_func(tok.v, ty_int);
    }
    return 0;
}

/* ---- C++: lambdas, bodies read in place of a call, templates ---- */

static void postfix_ops(Expr *e);
static void sym_attrs(Sym *s, const Attr *a, int is_inline, int storage);
static int ds_auto, ds_constexpr;
static Sym *cxx_member;
static Type *inst_rec;
static u32 inst_rec_name;
static Type *cxx_named_type(void);
static Token **last_pdef;
static u32 *last_npdef;

/* Work that waits for the end of the declaration being read: functions to generate from templates and lambdas. */
typedef struct Pend {
    Tmpl *t;
    TInst *ti;
    Lambda *lam;
    Sym *fn;
    Token *raw; /* or: a declaration made up here */
    u32 nraw;
    Token *mbody; /* or: the body of fn, a member function of a class (an instance ti of t, if t) */
    u32 nmbody;
    Ms *msm;      /* or: the instance msi of a function with a [[mcc::static]] parameter */
    MsInst *msi;
    struct Pend *next;
} Pend;

static Pend *pend_head, **pend_tail = &pend_head;

static Tmpl *cinst_t; /* the class template whose instance cinst_ti is being read */
static TInst *cinst_ti;

static Pend *pend_add(Tmpl *t, TInst *ti, Lambda *lam, Sym *fn)
{
    Pend *p = (Pend *)arena_alloc(&A, sizeof(Pend));
    p->t = t;
    p->ti = ti;
    p->lam = lam;
    p->fn = fn;
    *pend_tail = p;
    pend_tail = &p->next;
    return p;
}

static void ms_pend(Ms *m, MsInst *in)
{
    Pend *p = pend_add(0, 0, 0, in->fn);
    p->msm = m;
    p->msi = in;
}

/* Brings the members of a class into the current scope, as its member functions see them. */
static void cs_bind(void *cls)
{
    CScope *c = cs_get(cls, 0);
    Sym *s, *q;
    for (s = c ? c->syms : 0; s; s = s->cs_next) {
        for (q = c->syms; q != s && q->name != s->name; q = q->cs_next)
            ;
        if (q == s) {
            /* a copy, since the member may be in scope already */
            Sym *c2 = (Sym *)arena_alloc(&A, sizeof(Sym));
            *c2 = *s;
            bind(c2);
        }
    }
}

/* A copy of n tokens with a ';' after them, so that reading them again stops where they end. */
static Token *with_semi(const Token *t, u32 n)
{
    Token *out = (Token *)arena_alloc(&A, (n + 1) * sizeof(Token));
    if (n)
        memcpy(out, t, n * sizeof(Token));
    out[n].kind = T_SEMI;
    out[n].loc = n ? t[n - 1].loc : tok.loc;
    return out;
}

/* Collects the tokens from the current one up to the `close` (')' or ']') that ends what they are in, which
   becomes the current token. The tokens are the caller's to free. */
static u32 skim_to(int close, Token **out)
{
    Token *buf = 0;
    u32 n = 0, cap = 0, depth = 0;
    for (;;) {
        int k = tok.kind;
        if (k == T_EOF)
            error_at(tok.loc, "unexpected end of file");
        if (!depth && k == close)
            break;
        if (k == T_LPAREN || k == T_LBRACK || k == T_LBRACE)
            depth++;
        else if (k == T_RPAREN || k == T_RBRACK || k == T_RBRACE)
            depth--;
        if (n == cap) {
            cap = cap ? cap * 2 : 32;
            buf = (Token *)xrealloc(buf, cap * sizeof(Token));
        }
        buf[n++] = tok;
        next();
    }
    *out = buf;
    return n;
}

/* C99: the size of an array in a parameter may be any expression, of the parameters before it too ("void f(int n,
   double a[n][n])", "int g(int i, int a[i++])"). Where the list is read there is no function to work it out in,
   and the names are not yet declared; so a size that names a variable or something not declared is left out the
   first time (the array is one of unknown size: as a parameter it is a pointer all the same, and a pointer to it
   goes with a pointer to any array of its elements), and the definition reads the list a second time, in the
   function, when the parameters are there (func_def): then the sizes are computed, in their order, once. */
static int in_params;   /* parameter lists being read (the first time) */
static int pvla_found;  /* the list being read has such a size */
static Token *decl_ptoks; /* the outermost parameter list read last, if it has one: for func_def */
static u32 decl_nptoks;

/* At the size of an array in a parameter list: 1 if it is put off (the tokens are passed over, up to the ']'). */
static int param_size_deferred(void)
{
    Token *t;
    u32 n = skim_to(T_RBRACK, &t), k;
    int deferred = 0;
    for (k = 0; k < n && !deferred; k++)
        if (t[k].kind == T_IDENT) {
            Sym *s = lookup(t[k].v);
            const char *nm = intern_str(t[k].v);
            if (s ? s->kind == SK_VAR : strncmp(nm, "__builtin_", 10) != 0 && strcmp(nm, "__func__") != 0)
                deferred = 1;
        }
    if (!deferred)
        replay(t, n);
    free(t);
    return deferred;
}

/* [captures](parameters) -> type { body } */
static void lambda_expr(Expr *e)
{
    Lambda *lam = (Lambda *)arena_alloc(&A, sizeof(Lambda));
    Type *t;
    Field *f;
    static const Token rp = {T_RPAREN, 0, 0, 0, 0};
    next();
    while (tok.kind != T_RBRACK) {
        if (tok.kind == T_EOF)
            error_at(tok.loc, "unterminated lambda");
        lam->captures = 1;
        next();
    }
    next();
    if (tok.kind == T_LPAREN) {
        lam->params = grab_balanced(&lam->nparams);
        lam->params++; /* without the '(' */
        lam->nparams--;
    } else {
        lam->params = (Token *)arena_alloc(&A, sizeof(Token));
        lam->params[0] = rp;
        lam->nparams = 1;
    }
    while (tok.kind != T_LBRACE) {
        if (tok.kind == T_EOF || tok.kind == T_SEMI)
            error_at(tok.loc, "expected the body of the lambda");
        if (tok.kind == T_ARROW) {
            next();
            lam->ret = type_name();
        } else if (tok.kind == KW(KW_ATTRIBUTE)) {
            Attr a;
            memset(&a, 0, sizeof a);
            attributes(&a);
        } else {
            next(); /* mutable, noexcept */
        }
    }
    lam->body = grab_balanced(&lam->nbody);
    lam->level = level;
    lam->hide = hide;
    t = type_record(TY_STRUCT, 0);
    f = (Field *)arena_alloc(&A, sizeof(Field));
    f->name = intern_cstr("__l");
    f->ty = ty_char;
    type_layout(t, f, 0, 0);
    t->canon->lam = lam;
    set_expr(e, t, new_temp(t), 1);
}

/* A lambda that captures nothing can be had as a function: it is generated after the current declaration. */
static void lambda_to_fn(Expr *e, Type *to)
{
    Lambda *lam = (Lambda *)e->ty->canon->lam;
    if (!lam->fn) {
        static u32 seq;
        char nm[40];
        sprintf(nm, "__lambda%u", seq++);
        lam->fn = new_sym(intern_cstr(nm), SK_VAR, to->base);
        lam->fn->is_static = 1;
        lam->fn->c_link = 1;
        pend_add(0, 0, lam, lam->fn);
    }
    set_expr(e, to, ir_addr(F, sym_obj(lam->fn), 0), 0);
}

static void bind_inline_param(u32 name, Type *t, Expr *a, int cx)
{
    Sym *p;
    Expr x = *a, lv;
    if (t->kind == TY_REF) {
        ref_addr(&x, t->base);
        p = new_sym(name, SK_VAR, t->base);
        p->local = 1;
        p->byref = 1;
        p->slot = ir_new_slot(F, 8, 8);
        ir_store(F, M_64, ir_slot_addr(F, p->slot, 0), x.v);
    } else {
        rvalue(&x);
        if (cx && type_is_scalar(t) && type_is_scalar(x.ty)) {
            u64 iv = 0;
            double fv = 0;
            convert(&x, unqual(t));
            p = new_sym(name, SK_VAR, unqual(t));
            if (type_is_int(t) && ir_is_const(F, x.v, &iv)) {
                p->cv = 1;
                p->val = (i64)iv;
            } else if (type_is_float(t) && ir_is_fconst(F, x.v, &fv)) {
                p->cv = 2;
                p->fval = fv;
            }
            if (p->cv) {
                if (name)
                    bind(p);
                return;
            }
        }
        p = new_sym(name, SK_VAR, t);
        p->local = 1;
        p->slot = ir_new_slot(F, type_size(t), type_align(t));
        set_expr(&lv, unqual(t), ir_slot_addr(F, p->slot, 0), 1);
        assign(&lv, &x);
    }
    if (name)
        bind(p);
}

/* Reads a body in place of a call to it. fty: the function's type, or 0 when the parameters
   are tokens (through their ')'). The caller has set what the body may see. */
static void inline_run(Expr *res, Type *fty, Token *ptoks, u32 np, Token *body, u32 nb, Type *ret, Expr *av, u32 n,
                       int cx)
{
    struct Inl saved = inl;
    u32 s_break = break_blk, s_cont = cont_blk, k = 0, loc = tok.loc;
    Switch *s_sw = cur_switch;
    int s_stop = launch_stop;

    push_scope();
    launch_stop = 0;
    if (fty) {
        if (n != fty->nparams)
            error_at(loc, "wrong number of arguments");
        for (k = 0; k < n; k++)
            bind_inline_param(fty->pnames[k], fty->params[k], &av[k], cx);
    } else {
        replay(ptoks, np);
        while (tok.kind != T_RPAREN) {
            int st;
            Type *t = declspec(&st);
            u32 name = 0;
            if (k >= n)
                error_at(loc, "too few arguments to the lambda");
            if (ds_auto) {
                Type *at = av[k].ty;
                at = at->kind == TY_ARRAY ? type_ptr(at->base) : at->kind == TY_FUNC ? type_ptr(at) : unqual(at);
                t = t->quals ? type_qual(at, t->quals) : at;
            }
            t = declarator(t, &name);
            if (t->kind == TY_ARRAY)
                t = type_ptr(t->base);
            bind_inline_param(name, t, &av[k], 0);
            k++;
            if (!accept(T_COMMA))
                break;
        }
        if (tok.kind != T_RPAREN)
            error_at(tok.loc, "expected ')'");
        next();
        if (k != n)
            error_at(loc, "too many arguments to the lambda");
    }
    memset(&inl, 0, sizeof inl);
    inl.on = 1;
    inl.cx = cx;
    inl.ty = ret;
    inl.start = F->cur;
    break_blk = cont_blk = 0;
    cur_switch = 0;
    replay(body, nb);
    expect(T_LBRACE);
    compound(0);
    if (inl.direct) {
        F->cur = inl.ret_cur;
        *res = inl.val;
    } else {
        if (inl.end) {
            ir_jmp(F, inl.end);
            F->cur = inl.end;
        }
        if (inl.ty && inl.ty->kind != TY_VOID && inl.slot) {
            if (type_is_record(inl.ty)) {
                set_expr(res, inl.ty, ir_slot_addr(F, inl.slot - 1, 0), 0);
            } else {
                set_expr(res, inl.ty, ir_slot_addr(F, inl.slot - 1, 0), 1);
                rvalue(res);
            }
        } else {
            set_expr(res, ty_void, 0, 0);
        }
    }
    pop_scope();
    inl = saved;
    break_blk = s_break;
    cont_blk = s_cont;
    cur_switch = s_sw;
    launch_stop = s_stop;
}

/* A return statement, after its keyword, in a body read in place of a call. */
static void inline_return(void)
{
    Expr e, lv;
    if (tok.kind == T_SEMI) {
        next();
        if (!inl.ty)
            inl.ty = ty_void;
    } else {
        expr(&e);
        expect(T_SEMI);
        if (inl.direct)
            return; /* unreachable: the body has already returned */
        rvalue(&e);
        if (!inl.ty)
            inl.ty = e.ty;
        if (inl.ty->kind == TY_REF)
            error_at(tok.loc, "a lambda that returns a reference is not supported");
        if (inl.ty->kind != TY_VOID) {
            if (!inl.nret && F->cur == inl.start) {
                if (!type_is_record(inl.ty))
                    convert(&e, inl.ty);
                inl.val = e;
                inl.direct = 1;
                inl.ret_cur = F->cur;
                inl.nret++;
                F->cur = 0;
                return;
            }
            if (inl.direct)
                return; /* unreachable: the body has already returned */
            if (!inl.slot)
                inl.slot = 1 + ir_new_slot(F, type_size(inl.ty), type_align(inl.ty));
            set_expr(&lv, inl.ty, ir_slot_addr(F, inl.slot - 1, 0), 1);
            assign(&lv, &e);
        }
    }
    inl.nret++;
    if (!inl.end)
        inl.end = ir_new_block(F);
    ir_jmp(F, inl.end);
}

/* ---- templates ---- */

static u32 targs_key(const TArgs *a)
{
    Buf b;
    u32 k, id;
    memset(&b, 0, sizeof b);
    for (k = 0; k < a->n; k++) {
        if (a->a[k].ty) {
            mg_type(&b, a->a[k].ty);
        } else {
            mg_s(&b, "L");
            if (a->a[k].val < 0) {
                mg_s(&b, "n");
                mg_u(&b, (u64)-a->a[k].val);
            } else {
                mg_u(&b, (u64)a->a[k].val);
            }
            mg_s(&b, "E");
        }
    }
    if (!b.len)
        mg_s(&b, "v");
    id = intern((const char *)b.p, b.len);
    buf_free(&b);
    return id;
}

/* The '>' that closes template arguments; ">>" closes two lists. */
static void close_angle(void)
{
    if (tok.kind == T_GT)
        next();
    else if (tok.kind == T_SHR)
        tok.kind = T_GT;
    else if (tok.kind == T_GE)
        tok.kind = T_ASSIGN;
    else
        error_at(tok.loc, "expected '>' after template arguments");
}

static void one_targ(TArg *x)
{
    x->ty = 0;
    x->val = 0;
    if (tok.kind == T_IDENT && is_typename(&tok)) {
        Type *t = cxx_named_type();
        if (!t) {
            x->ty = type_name();
        } else if (cxx_member) {
            Sym *m = cxx_member;
            if (m->kind != SK_ENUM && m->cv != 1)
                error_at(tok.loc, "a template argument must be a type or an integer constant");
            x->val = m->val;
        } else {
            u32 nm = 0;
            x->ty = declarator(t, &nm);
        }
    } else if (is_typename(&tok)) {
        x->ty = type_name();
    } else {
        x->val = const_int_expr();
    }
}

/* <arguments>, the current token being the '<' */
static void parse_targs(TArgs *a)
{
    int saved = launch_stop;
    next();
    a->n = 0;
    launch_stop = 1; /* a '>' ends the list, it does not compare */
    while (tok.kind != T_GT && tok.kind != T_SHR && tok.kind != T_GE) {
        if (a->n == MAX_TARGS)
            error_at(tok.loc, "too many template arguments");
        one_targ(&a->a[a->n++]);
        if (!accept(T_COMMA))
            break;
    }
    launch_stop = saved;
    close_angle();
}

/* Binds the first n parameters of a template to their arguments, in the current scope. */
static void bind_targs(Tmpl *t, const TArgs *a, u32 n)
{
    u32 k;
    for (k = 0; k < n; k++) {
        TParam *p = &t->params[k];
        Sym *s;
        if (!p->name)
            continue;
        if (p->is_type) {
            if (!a->a[k].ty)
                error_at(tok.loc, "template parameter '%s' needs a type", intern_str(p->name));
            s = new_sym(p->name, SK_TYPEDEF, a->a[k].ty);
        } else {
            if (a->a[k].ty)
                error_at(tok.loc, "template parameter '%s' needs a value", intern_str(p->name));
            s = new_sym(p->name, SK_VAR, p->vty ? unqual(p->vty) : ty_int);
            s->cv = 1;
            s->val = s->ty->kind == TY_BOOL ? a->a[k].val != 0 : a->a[k].val;
        }
        bind(s);
    }
}

/* Gives the next argument its parameter's default; 0 if it has none. */
static int targ_default(Tmpl *t, TArgs *a)
{
    TParam *p = &t->params[a->n];
    Hide saved = hide;
    if (!p->def)
        return 0;
    hide = t->hide;
    hide_push(0, level);
    push_scope();
    bind_targs(t, a, a->n);
    replay(p->def, p->ndef + 1);
    one_targ(&a->a[a->n]);
    expect(T_SEMI);
    pop_scope();
    hide = saved;
    a->n++;
    return 1;
}

/* Completes the arguments from the parameters' defaults; 0 if one is missing. */
static int targs_defaults(Tmpl *t, TArgs *a)
{
    while (a->n < t->nparams)
        if (!targ_default(t, a))
            return 0;
    return 1;
}

static TInst *inst_find(Tmpl *t, const TArgs *a, int create)
{
    u32 key = targs_key(a);
    TInst *ti;
    for (ti = t->insts; ti; ti = ti->next)
        if (ti->key == key)
            return ti;
    if (!create)
        return 0;
    ti = (TInst *)arena_alloc(&A, sizeof(TInst));
    ti->key = key;
    ti->args = *a;
    ti->next = t->insts;
    t->insts = ti;
    return ti;
}

/* The class a class template gives for these arguments, defined if the template is. */
static Type *class_inst(Tmpl *t, TArgs *a)
{
    TInst *ti;
    Hide saved = hide;
    Sym *self;
    Buf b;
    if (a->n > t->nparams || !targs_defaults(t, a))
        error_at(tok.loc, "wrong number of arguments for template '%s'", intern_str(t->name));
    ti = inst_find(t, a, 1);
    if (ti->ty)
        return ti->ty;
    memset(&b, 0, sizeof b);
    mg_s(&b, intern_str(t->name));
    mg_s(&b, "I");
    mg_s(&b, intern_str(ti->key));
    mg_s(&b, "E");
    ti->ty = type_record(t->rkind, intern((const char *)b.p, b.len));
    ti->ty->ctm = t;
    ti->ty->cti = ti;
    buf_free(&b);
    if (!t->toks)
        return ti->ty; /* declared only */
    hide = t->hide;
    hide_push(0, level);
    push_scope();
    bind_targs(t, a, a->n);
    self = new_sym(t->name, SK_TYPEDEF, ti->ty);
    bind(self);
    inst_rec = ti->ty;
    inst_rec_name = t->name;
    replay(t->toks, t->ntoks);
    {
        Tmpl *st = cinst_t;
        TInst *sti = cinst_ti;
        cinst_t = t;
        cinst_ti = ti;
        declspec(0);
        cinst_t = st;
        cinst_ti = sti;
    }
    inst_rec = 0;
    expect(T_SEMI);
    pop_scope();
    hide = saved;
    return ti->ty;
}

/* A class template's name was read: its arguments follow. */
static Type *tmpl_class_use(Sym *s)
{
    TArgs a;
    a.n = 0;
    if (tok.kind == T_LT)
        parse_targs(&a);
    return class_inst(s->tmpl, &a);
}

/* A function template's type with its parameters left open. */
static Type *tmpl_pattern(Tmpl *t)
{
    Hide saved = hide;
    u32 k, name = 0;
    int st;
    Type *ty;
    if (t->tried)
        return t->pattern;
    t->tried = 1;
    hide = t->hide;
    hide_push(0, level);
    push_scope();
    for (k = 0; k < t->nparams; k++) {
        TParam *p = &t->params[k];
        Sym *s;
        if (!p->name)
            continue;
        if (p->is_type) {
            s = new_sym(p->name, SK_TYPEDEF, type_tparam(k));
        } else {
            s = new_sym(p->name, SK_VAR, p->vty ? unqual(p->vty) : ty_int);
            s->cv = 1;
            s->val = (i64)(TP_SENT + k); /* so that an array's length shows which parameter gives it */
        }
        bind(s);
    }
    replay(t->head, t->nhead + 1);
    ty = declspec(&st);
    ty = declarator(ty, &name);
    while (tok.kind != T_SEMI && tok.kind != T_EOF)
        next();
    expect(T_SEMI);
    pop_scope();
    hide = saved;
    if (ty->kind == TY_FUNC)
        t->pattern = ty;
    return t->pattern;
}

/* Finds the type parameters that make the pattern p fit the type at. */
static void unify(Type *p, Type *at, TArgs *a, u8 *known)
{
    if (p->kind == TY_TPARAM) {
        u32 k = (u32)p->len;
        if (k < MAX_TARGS && !known[k]) {
            int q = at->quals & ~p->quals;
            Type *u = unqual(at);
            if (u->quals) { /* a kind unqual() leaves alone */
                Type *c = (Type *)arena_alloc(&A, sizeof(Type));
                *c = *u;
                c->quals = 0;
                c->ptr_to = 0;
                u = c;
            }
            a->a[k].ty = q ? type_qual(u, q) : u;
            a->a[k].val = 0;
            known[k] = 1;
        }
        return;
    }
    if (p->kind == TY_PTR && (at->kind == TY_PTR || at->kind == TY_ARRAY))
        unify(p->base, at->base, a, known);
    if (p->kind == TY_ARRAY && at->kind == TY_ARRAY) {
        if (p->len >= TP_SENT && p->len < TP_SENT + MAX_TARGS && !known[p->len - TP_SENT]) {
            u32 k = (u32)(p->len - TP_SENT);
            a->a[k].ty = 0;
            a->a[k].val = (i64)at->len;
            known[k] = 1;
        }
        unify(p->base, at->base, a, known);
    }
}

static Sym *fn_inst(Tmpl *t, TArgs *a)
{
    TInst *ti = inst_find(t, a, 1);
    Hide saved = hide;
    Type *ty;
    Attr at;
    int storage, is_inline, is_cx;
    u32 name = 0;
    Sym *fn;
    if (ti->fn)
        return ti->fn;
    hide = t->hide;
    hide_push(0, level);
    push_scope();
    bind_targs(t, a, a->n);
    replay(t->head, t->nhead + 1);
    memset(&dcl_attr, 0, sizeof dcl_attr);
    last_pdef = 0;
    ty = declspec(&storage);
    at = ds_attr;
    is_inline = ds_inline;
    is_cx = ds_constexpr;
    ty = declarator(ty, &name);
    at.flags |= dcl_attr.flags;
    decl_suffix(&at);
    while (tok.kind != T_SEMI && tok.kind != T_EOF)
        next();
    expect(T_SEMI);
    pop_scope();
    hide = saved;
    if (ty->kind != TY_FUNC)
        error_at(tok.loc, "template '%s' is not a function", intern_str(t->name));
    fn = new_sym(t->name, SK_VAR, ty);
    fn->asmname = mg_func(t->name, t, ti, ty);
    fn->is_static = t->has_body;
    fn->is_cx = (u8)is_cx;
    fn->itm = t;
    fn->iti = ti;
    fn->pdef = last_pdef;
    fn->npdef = last_npdef;
    last_pdef = 0;
    sym_attrs(fn, &at, is_inline, storage);
    ti->fn = fn;
    if (t->has_body) {
        ti->queued = 1;
        pend_add(t, ti, 0, fn);
    }
    return fn;
}

/* The function a template gives for a call with these arguments, or 0 if it does not fit.
   given: the arguments written out, if any. av: the call's arguments, or 0 if it is not called. */
static Sym *tmpl_candidate(Sym *ts, TArgs *given, Expr *av, u32 n)
{
    Tmpl *t = ts->tmpl;
    TArgs a;
    u8 known[MAX_TARGS];
    u32 k;
    memset(known, 0, sizeof known);
    memset(&a, 0, sizeof a);
    if (given) {
        if (given->n > t->nparams)
            return 0;
        a = *given;
        for (k = 0; k < a.n; k++) {
            if ((a.a[k].ty != 0) != (t->params[k].is_type != 0))
                return 0;
            known[k] = 1;
        }
    }
    if (a.n < t->nparams && av) {
        Type *pat = tmpl_pattern(t);
        if (pat) {
            if (n > pat->nparams && !pat->variadic)
                return 0;
            for (k = 0; k < n && k < pat->nparams; k++) {
                Type *p = pat->params[k], *at = av[k].ty;
                if (p->kind == TY_REF) {
                    unify(p->base, at, &a, known);
                } else {
                    at = at->kind == TY_ARRAY ? type_ptr(at->base) : at->kind == TY_FUNC ? type_ptr(at) : unqual(at);
                    unify(p, at, &a, known);
                }
            }
        }
    }
    while (a.n < t->nparams) {
        /* deduced, or its default; a parameter after a default can still be deduced */
        if (known[a.n])
            a.n++;
        else if (!targ_default(t, &a))
            return 0;
    }
    if (av && n != t->nfparams) {
        /* cheap rejection by the number of parameters, before the declaration is read */
        Type *pat = t->tried ? t->pattern : 0;
        if (pat && n > pat->nparams && !pat->variadic)
            return 0;
    }
    return fn_inst(t, &a);
}

/* A call of a constexpr function with constant arguments is worked out here, by reading
   its body with the parameters as constants. Returns 0 if that cannot be done. */
static int cx_try(Expr *e, Sym *f, Expr *av, u32 n)
{
    u32 k;
    Hide saved = hide;
    Hide none;
    Token *body = f->body;
    u32 nbody = f->nbody;
    if (f->is_cx && !body && f->itm && !f->cls && f->itm->has_body && !f->iti->spec) {
        body = f->itm->toks + f->itm->nhead;
        nbody = f->itm->ntoks - f->itm->nhead;
    }
    if (!f->is_cx || !body || n != f->ty->nparams)
        return 0;
    for (k = 0; k < n; k++) {
        Expr x = av[k];
        u64 iv;
        double fv;
        if (x.lval || !type_is_scalar(x.ty) || !(ir_is_const(F, x.v, &iv) || ir_is_fconst(F, x.v, &fv)))
            return 0;
    }
    memset(&none, 0, sizeof none);
    hide = f->itm ? f->itm->hide : none;
    hide_push(0, level);
    push_scope();
    if (f->itm) {
        bind_targs(f->itm, &f->iti->args, f->iti->args.n);
        if (f->cls)
            bind(new_sym(f->itm->name, SK_TYPEDEF, f->iti->ty));
    }
    if (f->cls)
        cs_bind(f->cls);
    inline_run(e, f->ty, 0, 0, body, nbody, f->ty->base->kind == TY_REF ? 0 : unqual(f->ty->base), av, n, 1);
    pop_scope();
    hide = saved;
    return 1;
}

/* A function type with a parameter that is a lambda that captures: its instances are only ever read in place. */
static int lam_param(Type *fty)
{
    u32 k;
    for (k = 0; fty && fty->kind == TY_FUNC && k < fty->nparams; k++)
        if (LAM(fty->params[k]) && LAM(fty->params[k])->captures)
            return 1;
    return 0;
}

/* A function template called with a lambda that captures: its instance is read in place of the call, so that the
   lambda, read again where the template calls it, still sees the locals it captured (a function of its own would not). */
static int lam_try(Expr *e, Sym *f, Expr *av, u32 n)
{
    u32 k;
    int any = 0;
    Hide saved = hide;
    Hide none;
    Token *body;
    u32 nbody;
    if (!f->itm || f->cls || !f->itm->has_body || f->iti->spec || n != f->ty->nparams || f->ty->variadic)
        return 0;
    for (k = 0; k < n; k++)
        if (LAM(av[k].ty) && LAM(av[k].ty)->captures)
            any = 1;
    if (!any)
        return 0;
    body = f->itm->toks + f->itm->nhead;
    nbody = f->itm->ntoks - f->itm->nhead;
    memset(&none, 0, sizeof none);
    hide = f->itm->hide;
    hide_push(0, level);
    push_scope();
    bind_targs(f->itm, &f->iti->args, f->iti->args.n);
    inline_run(e, f->ty, 0, 0, body, nbody, f->ty->base->kind == TY_REF ? 0 : unqual(f->ty->base), av, n, 0);
    pop_scope();
    hide = saved;
    (void)none;
    return 1;
}

static void launch_config(u32 loc);
static Sym *ctor_set(Type *t);
static void ctor_call(Expr *e, Sym *set, Expr *av, u32 n, u32 loc);

/* Expressions that only C++ has. Returns 0, having read nothing, if the current token starts none. */
static int cxx_primary(Expr *e)
{
    u32 loc = tok.loc;
    Sym *s, *ms = 0;
    Type *t;
    switch (tok.kind) {
    case T_LBRACK:
        lambda_expr(e);
        return 1;
    case KW(KW_CHAR): case KW(KW_SHORT): case KW(KW_INT): case KW(KW_LONG): case KW(KW_FLOAT): case KW(KW_DOUBLE):
    case KW(KW_SIGNED): case KW(KW_UNSIGNED): case KW(KW_BOOL):
        goto type;
    case T_IDENT:
        break;
    default:
        return 0;
    }
    s = lookup(tok.v);
    if (!s) {
        if (tok.v == id_static_cast || tok.v == id_reinterpret_cast || tok.v == id_const_cast) {
            next();
            if (tok.kind != T_LT)
                error_at(tok.loc, "expected '<'");
            next();
            t = type_name();
            close_angle();
            expect(T_LPAREN);
            expr(e);
            expect(T_RPAREN);
            do_cast(e, t, loc);
            return 1;
        }
        if (tok.v == id_is_same) {
            Type *a, *b;
            next();
            expect(T_LPAREN);
            a = type_name();
            expect(T_COMMA);
            b = type_name();
            expect(T_RPAREN);
            set_int(e, ty_bool, !((a->quals ^ b->quals) & ~Q_PUN) && type_compatible(unqual(a), unqual(b)));
            e->konst = 1;
            return 1;
        }
        if (find_tag(tok.v) || tok.v == id_typename || tok.v == id_decltype)
            goto type;
        return 0;
    }
    if (s->kind == SK_TYPEDEF || (s->kind == SK_TEMPLATE && s->is_ctmpl))
        goto type;
    if (s->real)
        return 0;
    if (s->cv && s == cv_lvalue) {
        u32 addr = new_temp(s->ty);
        next();
        cv_lvalue = 0;
        store_val(s->ty, addr, s->cv == 1 ? ir_const(F, type_ir(s->ty), (u64)s->val) : ir_fconst(F, type_ir(s->ty), s->fval));
        set_expr(e, s->ty, addr, 1);
        return 1;
    }
    if (s->cv) {
        next();
        if (s->cv == 1)
            set_int(e, s->ty, (u64)s->val);
        else
            set_expr(e, s->ty, ir_fconst(F, type_ir(s->ty), s->fval), 0);
        e->konst = s->cv == 1;
        return 1;
    }
    if (s->kind == SK_VAR && LAM(s->ty)) {
        next();
        set_expr(e, s->ty, new_temp(s->ty), 1);
        return 1;
    }
fcall:
    if (ms || s->kind == SK_TEMPLATE || (s->kind == SK_VAR && !s->local && s->ty->kind == TY_FUNC &&
                                         (s->over || s->pdef || s->is_cx))) {
        TArgs given;
        Expr av[64];
        Sym *f = 0, *c;
        int has_given = 0, any_t = 0;
        u32 n;
        for (c = s; c; c = c->over)
            if (c->kind == SK_TEMPLATE)
                any_t = 1;
        if (!ms)
            next();
        if (any_t && tok.kind == T_LT) {
            parse_targs(&given);
            has_given = 1;
        }
        if (opt_cuda && tok.kind == T_SHL && peek()->kind == T_LT)
            launch_config(loc); /* through the '(' */
        else if (tok.kind == T_LPAREN)
            next();
        else {
            /* named, not called: it must be clear which one is meant */
            for (c = s; c && !f; c = c->over) {
                if (c->kind == SK_TEMPLATE && has_given)
                    f = tmpl_candidate(c, &given, 0, 0);
                else if (c->kind == SK_VAR && !has_given)
                    f = c;
            }
            if (!f)
                error_at(loc, "cannot tell which '%s' is meant", intern_str(s->name));
            if (f->ms)
                error_at(loc, "'%s' has a [[mcc::static]] parameter: it can be called or launched, but has no address (each value is another function)",
                         intern_str(f->name));
            set_expr(e, f->ty, ir_addr(F, sym_obj(f), 0), 0);
            return 1;
        }
        {
            struct Launch lc = launch;
            launch.on = 0;
            n = parse_args(av, 64);
            f = overload_pick(s, has_given ? &given : 0, av, n, loc);
            if (!lc.on && f->is_cx && f->objsym != NOSYM && cx_is_fn(f->objsym)) {
                /* a constexpr function whose code is known: cx.c runs it (loops, locals, structures); what it
                   cannot do is left to the reading of the body in place below, and then to the call */
                Expr r;
                set_expr(&r, f->ty, ir_addr(F, sym_obj(f), 0), 0);
                rvalue(&r);
                cx_quiet++;
                if (cx_call(&r, loc, av, n, f)) {
                    cx_quiet--;
                    *e = r;
                    return 1;
                }
                cx_quiet--;
            }
            if (!lc.on && cx_try(e, f, av, n))
                return 1;
            if (!lc.on && lam_try(e, f, av, n))
                return 1;
            launch = lc;
        }
        set_expr(e, f->ty, ir_addr(F, sym_obj(f), 0), 0);
        call_pre = av;
        call_npre = n;
        call_sym = f;
        call(e);
        return 1;
    }
    return 0;
type:
    t = tok.kind == T_IDENT ? cxx_named_type() : 0;
    if (!t)
        t = declspec(0);
    if (cxx_member) {
        Sym *m = cxx_member;
        cxx_member = 0;
        if (m->kind == SK_VAR && m->ty->kind == TY_FUNC) {
            s = ms = m;
            goto fcall;
        }
        if (m->kind == SK_ENUM || m->cv == 1) {
            set_int(e, m->ty, (u64)m->val);
            e->konst = 1;
        } else if (m->cv == 2) {
            set_expr(e, m->ty, ir_fconst(F, type_ir(m->ty), m->fval), 0);
        } else {
            set_expr(e, m->ty, ir_addr(F, m->objsym, 0), 1);
        }
        return 1;
    }
    if (tok.kind == T_LPAREN && ctor_set(t)) {
        Expr av[32];
        u32 n;
        next();
        n = parse_args(av, 32);
        ctor_call(e, ctor_set(t), av, n, loc);
        return 1;
    }
    if (tok.kind == T_LPAREN) {
        int saved_stop = launch_stop;
        launch_stop = 0;
        next();
        if (tok.kind == T_RPAREN) {
            if (!type_is_scalar(t))
                error_at(loc, "a value of this type cannot be made from nothing");
            set_int(e, ty_int, 0);
        } else {
            expr(e);
        }
        launch_stop = saved_stop;
        expect(T_RPAREN);
        do_cast(e, t, loc);
    } else if (tok.kind == T_LBRACE) {
        compound_literal(e, t);
    } else {
        error_at(loc, "expected '(' after a type name");
    }
    return 1;
}

/* CUDA: <<<grid, block[, shared bytes[, stream]]>>> and the '(' after it; the call that follows is a launch. */
static void launch_config(u32 loc)
{
    Expr c[4];
    int n = 0, k, saved_stop;
    u32 dims[2];
    next();
    next();
    saved_stop = launch_stop;
    launch_stop = 2; /* only the closing >>> ends an expression */
    launch.kmask = 0;
    {
        /* the tokens up to the closing >>>, kept (and put back to be read now) */
        Token *buf = 0, *ct;
        u32 nb = 0, cap = 0, depth = 0, x = 0, from = 0, j;
        for (;;) {
            int kd = tok.kind;
            if (kd == T_EOF)
                error_at(loc, "unexpected end of file in the parameters of a launch");
            if (!depth && kd == T_GT && nb && buf[nb - 1].kind == T_SHR)
                break;
            if (nb == cap) {
                cap = cap ? cap * 2 : 32;
                buf = (Token *)xrealloc(buf, cap * sizeof(Token));
            }
            buf[nb++] = tok;
            if (kd == T_LPAREN || kd == T_LBRACK || kd == T_LBRACE)
                depth++;
            else if ((kd == T_RPAREN || kd == T_RBRACK || kd == T_RBRACE) && depth)
                depth--;
            next();
        }
        ct = (Token *)arena_alloc(&A, (nb ? nb : 1) * sizeof(Token));
        memcpy(ct, buf, nb * sizeof(Token));
        free(buf);
        launch.xn[0] = launch.xn[1] = launch.xn[2] = 0;
        for (j = 0, depth = 0; j < nb; j++) {
            int kd = ct[j].kind;
            if (kd == T_LPAREN || kd == T_LBRACK || kd == T_LBRACE)
                depth++;
            else if ((kd == T_RPAREN || kd == T_RBRACK || kd == T_RBRACE) && depth)
                depth--;
            if (!depth && (kd == T_COMMA || j == nb - 1)) { /* (the last is the >> of the closing >>>) */
                if (x < 3) {
                    launch.xt[x] = ct + from;
                    launch.xn[x] = j - from;
                }
                x++;
                from = j + 1;
            }
        }
        replay(ct, nb);
    }
    for (;;) {
        if (n == 4)
            error_at(loc, "too many launch parameters");
        assign_expr(&c[n]);
        rvalue(&c[n]);
        n++;
        if (!accept(T_COMMA))
            break;
    }
    launch_stop = saved_stop;
    expect(T_SHR);
    expect(T_GT);
    if (n < 2)
        error_at(loc, "a launch needs a grid and a block size");
    for (k = 0; k < 2; k++) {
        if (type_is_record(c[k].ty)) {
            if (type_size(c[k].ty) != 12)
                error_at(loc, "a launch size must be a dim3 or an integer");
            dims[k] = c[k].v;
        } else {
            u32 t = ir_slot_addr(F, ir_new_slot(F, 12, 4), 0);
            u64 kc;
            convert(&c[k], ty_uint);
            if (ir_is_const(F, c[k].v, &kc)) {
                /* an integer: (n, 1, 1) */
                launch.kv[3 * k] = (u32)kc;
                launch.kv[3 * k + 1] = launch.kv[3 * k + 2] = 1;
                launch.kmask |= (u8)(7 << (3 * k));
            } else {
                launch.kv[3 * k + 1] = launch.kv[3 * k + 2] = 1;
                launch.kmask |= (u8)(6 << (3 * k));
            }
            ir_store(F, M_32, t, c[k].v);
            {
                u32 sq70_ = ir_const(F, IT_I32, 1);
                u32 sq71_ = ir_ins(F, OP_ADD, IT_I64, t, ir_const(F, IT_I64, 4));
                ir_store(F, M_32, sq71_, sq70_);
            }
            {
                u32 sq72_ = ir_const(F, IT_I32, 1);
                u32 sq73_ = ir_ins(F, OP_ADD, IT_I64, t, ir_const(F, IT_I64, 8));
                ir_store(F, M_32, sq73_, sq72_);
            }
            dims[k] = t;
        }
    }
    if (n > 2)
        convert(&c[2], ty_ulong);
    if (n > 3)
        convert(&c[3], type_ptr(ty_void));
    if (tok.kind != T_LPAREN)
        error_at(tok.loc, "expected '(' after the launch parameters");
    next();
    launch.on = 1;
    launch.grid = dims[0];
    launch.block = dims[1];
    launch.shm = n > 2 ? c[2].v : ir_const(F, IT_I64, 0);
    launch.stream = n > 3 ? c[3].v : ir_const(F, IT_I64, 0);
    {
        u64 kc;
        if (ir_is_const(F, launch.shm, &kc) && kc <= 0xffffffffUL) {
            launch.kv[6] = (u32)kc;
            launch.kmask |= 64;
        }
    }
}

static u32 reg_addr_v; /* the address of the last register variable read by primary (for &: C23 6.5.3.2p1) */

static void primary(Expr *e)
{
    Sym *s;
    u32 loc = tok.loc;
    if (opt_cxx && cxx_primary(e))
        return;
    switch (tok.kind) {
    case T_NUM: {
        u64 iv;
        double fv;
        int flags;
        if (lex_number(&tok, &iv, &fv, &flags)) {
            Type *t = flags & NUM_FLOAT ? ty_float : flags & NUM_LONG ? ty_ldouble : ty_double;
            set_expr(e, t, ir_fconst(F, type_ir(t), fv), 0);
            if (flags & NUM_IMAG)
                cx_make(e, type_vector(t, 2, 2), ir_fconst_bits(F, type_ir(t), 0), e->v);
        } else {
            Type *t;
            int dec = flags & NUM_DECIMAL;
            if (flags & NUM_LLONG)
                t = (flags & NUM_UNSIGNED) || iv > 0x7fffffffffffffffUL ? ty_ullong : ty_llong;
            else if (flags & NUM_UNSIGNED)
                t = (flags & NUM_LONG) || iv > 0xffffffffUL ? ty_ulong : ty_uint;
            else if (flags & NUM_LONG)
                t = iv > 0x7fffffffffffffffUL ? ty_ulong : ty_long;
            else if (iv <= 0x7fffffffUL)
                t = ty_int;
            else if (!dec && iv <= 0xffffffffUL)
                t = ty_uint;
            else if (iv <= 0x7fffffffffffffffUL)
                t = ty_long;
            else
                t = ty_ulong;
            set_int(e, t, iv);
        }
        next();
        return;
    }
    case T_CHAR: {
        int k = lex_prefix(&tok);
        set_int(e, k == 2 ? ty_ushort : k == 3 ? ty_uint : k == 4 ? ty_uchar : ty_int, (u64)(i64)lex_char(&tok));
        next();
        return;
    }
    case T_STR: {
        Buf b;
        int k;
        memset(&b, 0, sizeof b);
        k = string_literal(&b);
        set_expr(e, type_array(k == 1 ? ty_int : k == 2 ? ty_ushort : k == 3 ? ty_uint : ty_char,
                               k == 1 || k == 3 ? b.len / 4 : k == 2 ? b.len / 2 : b.len, 1),
                 ir_addr(F, string_sym_al(b.p, b.len, k == 1 || k == 3 ? 4 : k == 2 ? 2 : 1), 0), 1);
        buf_free(&b);
        return;
    }
    case T_LPAREN: {
        int saved_stop = launch_stop;
        launch_stop = 0;
        next();
        if (tok.kind == T_LBRACE)
            stmt_expr(e);
        else
            expr(e);
        launch_stop = saved_stop;
        expect(T_RPAREN);
        return;
    }
    case KW(KW_GENERIC): {
        Expr c, r;
        Type *ct;
        Token *dflt = 0;
        u32 ndflt = 0;
        int done = 0;
        next();
        expect(T_LPAREN);
        dead_expr(&c);
        {
            u32 saved = F->cur;
            F->cur = 0;
            rvalue(&c);
            dead_close();
            F->cur = saved;
        }
        ct = unqual(c.ty);
        expect(T_COMMA);
        for (;;) {
            if (accept(KW(KW_DEFAULT))) {
                expect(T_COLON);
                ndflt = skim(&dflt);
                if (!dflt)
                    error_at(loc, "empty default association");
            } else {
                Type *t = type_name();
                expect(T_COLON);
                if (!done && type_compatible(t, ct) && t->quals == 0) {
                    assign_expr(e);
                    done = 1;
                } else {
                    dead_expr(&r);
                }
            }
            if (!accept(T_COMMA))
                break;
        }
        if (!done) {
            if (!dflt)
                error_at(loc, "no association matches the type");
            replay(dflt, ndflt);
            assign_expr(e);
        }
        expect(T_RPAREN);
        return;
    }
    case T_IDENT:
        if (builtin(e))
            return;
        break;
    default:
        error_at(loc, "expected expression before '%s'", tok_text(&tok));
    }

    if (tok.v == id_va_start || tok.v == id_va_end) {
        int start = tok.v == id_va_start;
        Expr ap, dummy;
        next();
        expect(T_LPAREN);
        assign_expr(&ap);
        if (start && opt_arch == ARCH_X64) {
            x64_va_start(&ap);
            if (accept(T_COMMA))
                assign_expr(&dummy);
        } else if (start) {
            u32 k, n = opt_target == TARGET_LINUX ? 3 : 1;
            need_lvalue(&ap);
            /* Linux: where the stack arguments begin, then the ends of the two
               areas of saved registers, then how far below those ends the
               first unnamed argument is */
            for (k = 0; k < n; k++) {
                u32 v = ir_raw(F, OP_VASTART, IT_I64, k, 0);
                if (F->cur)
                    ir_append(F, F->cur, v);
                ir_store(F, M_64, ir_ins(F, OP_ADD, IT_I64, ap.v, ir_const(F, IT_I64, 8 * k)), v);
            }
            if (n == 3) {
                u32 gr = cur_named_gr > 8 ? 8 : cur_named_gr, fr = cur_named_fr > 8 ? 8 : cur_named_fr;
                {
                    u32 sq74_ = ir_const(F, IT_I32, (u64)(-(i64)(8 - gr) * 8));
                    u32 sq75_ = ir_ins(F, OP_ADD, IT_I64, ap.v, ir_const(F, IT_I64, 24));
                    ir_store(F, M_32, sq75_, sq74_);
                }
                {
                    u32 sq76_ = ir_const(F, IT_I32, opt_no_fp ? 0 : (u64)(-(i64)(8 - fr) * 16));
                    u32 sq77_ = ir_ins(F, OP_ADD, IT_I64, ap.v, ir_const(F, IT_I64, 28));
                    ir_store(F, M_32, sq77_, sq76_);
                }
            }
            if (accept(T_COMMA))
                assign_expr(&dummy);
        }
        expect(T_RPAREN);
        set_expr(e, ty_void, 0, 0);
        return;
    }
    if (tok.v == id_va_arg) {
        Expr ap;
        Type *t;
        u32 p;
        next();
        expect(T_LPAREN);
        assign_expr(&ap);
        if (opt_arch != ARCH_X64)
            need_lvalue(&ap);
        expect(T_COMMA);
        t = type_name();
        expect(T_RPAREN);
        if (opt_arch == ARCH_X64) {
            x64_va_arg(e, &ap, t);
            return;
        }
        if (opt_target == TARGET_LINUX) {
            /* from the saved registers while they last, then from the stack */
            int fp = type_is_float(t);
            u32 words = type_is_record(t) ? abi_words(t) : type_is_128(t) ? 2 : 1;
            u32 step = (fp ? 16 : 8) * (words ? words : 1), nstack = words ? words : 1;
            u32 offs_at = ir_ins(F, OP_ADD, IT_I64, ap.v, ir_const(F, IT_I64, fp ? 28 : 24));
            u32 top_at = ir_ins(F, OP_ADD, IT_I64, ap.v, ir_const(F, IT_I64, fp ? 16 : 8));
            u32 slot = new_temp(type_ptr(ty_char)), offs, next_offs, a;
            u32 try = ir_new_block(F), reg = ir_new_block(F), stk = ir_new_block(F), done = ir_new_block(F);
            offs = ir_load(F, IT_I32, M_32, offs_at);
            next_offs = ir_ins(F, OP_ADD, IT_I32, offs, ir_const(F, IT_I32, step));
            if (F->cur) {
                ir_br(F, ir_ins(F, OP_SLT, IT_I32, offs, ir_const(F, IT_I32, 0)), try, stk);
                F->cur = try;
                ir_store(F, M_32, offs_at, next_offs);
                ir_br(F, ir_ins(F, OP_SLE, IT_I32, next_offs, ir_const(F, IT_I32, 0)), reg, stk);
                F->cur = reg;
                a = ir_ins(F, OP_ADD, IT_I64, ir_load(F, IT_I64, M_64, top_at), ir_ins(F, OP_SEXT32, IT_I64, offs, 0));
                ir_store(F, M_64, slot, a);
                ir_jmp(F, done);
                F->cur = stk;
                a = ir_load(F, IT_I64, M_64, ap.v);
                ir_store(F, M_64, ap.v, ir_ins(F, OP_ADD, IT_I64, a, ir_const(F, IT_I64, 8 * nstack)));
                ir_store(F, M_64, slot, a);
                ir_jmp(F, done);
                F->cur = done;
            }
            p = ir_load(F, IT_I64, M_64, slot);
            if (type_is_record(t) && !words)
                p = ir_load(F, IT_I64, M_64, p); /* a large record is passed by its address */
            set_expr(e, t, p, 1);
            return;
        }
        p = ir_load(F, IT_I64, M_64, ap.v);
        ir_store(F, M_64, ap.v, ir_ins(F, OP_ADD, IT_I64, p, ir_const(F, IT_I64, 8)));
        if (type_is_record(t))
            set_expr(e, t, ir_load(F, IT_I64, M_64, p), 0);
        else
            set_expr(e, t, p, 1);
        return;
    }

    s = lookup(tok.v);
    if (!s && (opt_c23 || opt_cxx)) {
        if (tok.v == id_nullptr) {
            next();
            set_int(e, ty_long, 0);
            convert(e, type_ptr(ty_void));
            e->konst = 1;
            return;
        }
        if (tok.v == id_true || tok.v == id_false) {
            int v = tok.v == id_true;
            next();
            set_int(e, ty_bool, (u64)v); /* (C23's true and false are of type bool) */
            return;
        }
    }
    if (!s && !opt_cxx && peek()->kind == T_LPAREN && strcmp(intern_str(tok.v), "alloca") == 0) {
        /* alloca with no declaration is the builtin, as gcc and clang have it (it is no function of the C library
           to declare as int alloca() and call) */
        tok.v = intern_cstr("__builtin_alloca");
        if (builtin(e))
            return;
    }
    if (!s) {
        /* C89: a call to an undeclared function declares it as int f(); C++ / CUDA have no implicit declarations (nvcc and
           clang stop here: a missing header showed up only at the link, as an undefined int-returning function) */
        if (peek()->kind != T_LPAREN || (opt_cxx && !getenv("MCC_IMPLICIT_CXX")))
            error_at(loc, "'%s' undeclared", intern_str(tok.v));
        names_reserve(tok.v);
        s = gsyms[tok.v];
        if (!s) {
            if (opt_cxx)
                warn_at(loc, "'%s' undeclared: implicitly int %s() (MCC_IMPLICIT_CXX)", intern_str(tok.v), intern_str(tok.v));
            else
                implicit_call(loc, tok.v);
            s = new_sym(tok.v, SK_VAR, type_func(ty_int, 0, 0, 0, 0, 1));
            gsyms[tok.v] = s;
        }
    }
    next();
    if (s->real)
        s = s->real;
    switch (s->kind) {
    case SK_ENUM:
        set_int(e, s->ty, (u64)s->val);
        return;
    case SK_TYPEDEF:
        error_at(loc, "unexpected type name '%s'", intern_str(s->name));
    }
    if (s->cv) {
        /* the counter of a loop being unrolled, in the condition and in each copy of the body (C; cxx_primary
           does the same for C++): a constant, so that arrays indexed by it are values from the first split on */
        if (s == cv_lvalue) {
            u32 addr = new_temp(s->ty);
            cv_lvalue = 0;
            store_val(s->ty, addr, s->cv == 1 ? ir_const(F, type_ir(s->ty), (u64)s->val) : ir_fconst(F, type_ir(s->ty), s->fval));
            set_expr(e, s->ty, addr, 1);
        } else if (s->cv == 1) {
            set_int(e, s->ty, (u64)s->val);
            e->konst = 1;
        } else {
            set_expr(e, s->ty, ir_fconst(F, type_ir(s->ty), s->fval), 0);
        }
        return;
    }
    if (s->local) {
        u32 addr = ir_slot_addr(F, s->slot, 0);
        if (s->byref)
            addr = ir_load(F, IT_I64, M_64, addr);
        set_expr(e, s->ty, addr, 1);
        if (s->aflags & AT_REGISTER)
            reg_addr_v = addr;
    } else if ((s->aflags & AT_REGISTER) && s->asmname && strcmp(intern_str(s->asmname), "sp") == 0) {
        /* register unsigned long current_stack_pointer asm("sp") */
        u32 v = ir_raw(F, OP_FRAMEADDR, IT_I64, 3, 0);
        if (F->cur)
            ir_append(F, F->cur, v);
        set_expr(e, s->ty, v, 0);
    } else if (s->is_tls) {
        /* this thread's copy */
        set_expr(e, s->ty, ir_ins(F, OP_TLS, IT_I64, ir_addr(F, sym_obj(s), 0), 0), 1);
    } else {
    {
        /* an object that is another one under a second name (__attribute__((alias("a")))) is read and written as that one,
           or the optimiser would take the two names for two objects (gcc.c-torture alias-2.c: "b[off] = 1; a[off] = 2;"
           read b[off] back as 1). A weak alias may still be replaced when linking and stays itself. */
        Sym *o = s;
        if (s->alias && s->ty->kind != TY_FUNC && !(s->aflags & AT_WEAK) && s->alias < names_cap && gsyms[s->alias] &&
            gsyms[s->alias]->kind == SK_VAR && gsyms[s->alias]->ty && gsyms[s->alias]->ty->kind != TY_FUNC && !gsyms[s->alias]->alias)
            o = gsyms[s->alias];
        if (s->ms && tok.kind != T_LPAREN && tok.kind != T_SHL)
            error_at(tok.loc, "'%s' has a [[mcc::static]] parameter: it can be called or launched, but has no address (each value is another function)",
                     intern_str(s->name));
        set_expr(e, s->ty, ir_addr(F, sym_obj(o), 0), s->ty->kind != TY_FUNC);
        if (s->ty->kind == TY_FUNC) {
            last_fn_sym = s;
            last_fn_v = e->v;
        }
    }
    }
}

static void postfix_ops(Expr *e)
{
    for (;;) {
        u32 loc = tok.loc;
        switch (tok.kind) {
        case T_SHL:
            if (!opt_cuda || peek()->kind != T_LT || e->ty->kind != TY_FUNC)
                return;
            launch_config(loc);
            call(e);
            break;
        case T_LBRACK: {
            Expr idx;
            int saved_stop = launch_stop, amp = ub_amp;
            Type *aty = e->ty; /* (an array: its extent goes on the address, see below) */
            u32 flex = opt_san && e->v && e->v == ub_flex_v;
            ub_amp = 0;
            next();
            rvalue(e);
            launch_stop = 0;
            expr(&idx);
            launch_stop = saved_stop;
            rvalue(&idx);
            expect(T_RBRACK);
            if (opt_san & (SAN_BOUNDS | SAN_NULL | SAN_ALIGN))
                ub_subscript(e, aty, &idx, flex, amp, loc);
            ub_amp = amp;
            if (VK(e->ty) == 1) {
                e->ty = type_ptr(e->ty->canon->base); /* the elements, as an array */
                e->lval = 0;
            }
            if (aty && aty->kind == TY_ARRAY && !aty->vslot && aty->len > 1 && type_is_int(idx.ty) && idx.v &&
                warn_on(W_ARRAY_BOUNDS) && live()) {
                u64 c;
                if (ir_is_const(F, idx.v, &c)) {
                    i64 s = type_is_unsigned(idx.ty) || type_size(idx.ty) == 8 ? (i64)c : (i64)(i32)(u32)c;
                    if (s < 0 || (u64)s > aty->len || ((u64)s == aty->len && !in_addrof))
                        warnw(W_ARRAY_BOUNDS, loc, "the index %ld is outside the array (of %lu elements)", (long)s,
                              (unsigned long)aty->len);
                }
            }
            binop(T_PLUS, e, &idx, loc);
            if (e->ty->kind != TY_PTR)
                error_at(loc, "subscripted value is not an array or pointer");
            /* host: an element of an array (of known size) at a variable index stays inside the array: the sum
               remembers the array's bytes (Ins.c of OP_ADD, otherwise unused), so that opt_split can take the
               array apart from the scalars of the record or frame it is in (a decoder's state with x[k]) */
            if (!opt_cuda && aty && aty->kind == TY_ARRAY && type_size(aty) && type_size(aty) < 0x10000000 && e->v &&
                F->ins[e->v].op == OP_ADD && F->ins[e->v].ty == IT_I64 && !F->ins[e->v].c)
                F->ins[e->v].c = (u32)type_size(aty);
            e->ty = e->ty->base;
            /* (C: the elements of a const array are const: "const A a" with A an array type, the array member of a
               const structure) */
            if (!opt_cxx && aty && aty->kind == TY_ARRAY && (aty->quals & Q_CONST) && !(e->ty->quals & Q_CONST))
                e->ty = type_qual(e->ty, Q_CONST);
            e->lval = 1;
            break;
        }
        case T_LPAREN:
            ub_amp = 0;
            next();
            if (opt_cxx && LAM(e->ty)) {
                Expr av[32];
                Lambda *lam = LAM(e->ty);
                u32 n = parse_args(av, 32);
                Hide saved = hide;
                hide = lam->hide;
                hide_push(lam->level, level);
                inline_run(e, 0, lam->params, lam->nparams, lam->body, lam->nbody, lam->ret, av, n, 0);
                hide = saved;
                break;
            }
            call(e);
            break;
        case T_DOT:
            next();
            member(e, 0);
            break;
        case T_ARROW:
            next();
            member(e, 1);
            break;
        case T_INC:
        case T_DEC:
            incdec(e, tok.kind == T_INC ? T_PLUS : T_MINUS, 1);
            next();
            break;
        default:
            return;
        }
    }
}

static void postfix(Expr *e)
{
    primary(e);
    postfix_ops(e);
}

/* (type){ ... }: the current token is the brace. */
static void compound_literal(Expr *e, Type *t)
{
    if (F == const_func) {
        Sym *s = new_sym(0, SK_VAR, t);
        s->is_static = 1;
        s->objsym = obj_add_sym(O, 0, SEC_UNDEF, 0, 0);
        static_init_sym(s);
        sym_align(s->objsym, s->ty);
        set_expr(e, s->ty, ir_addr(F, s->objsym, 0), 1);
    } else {
        initializer_for(e, t);
    }
}

static void unary(Expr *e)
{
    u32 loc = tok.loc;
    int it;
    if (tok.kind == T_IDENT && (tok.v == id_real || tok.v == id_imag) && !lookup(tok.v)) {
        int im = tok.v == id_imag;
        Expr a;
        next();
        cast_expr(e);
        if (VK(e->ty) == 2) {
            vec_elem(e, (u32)im, &a);
            *e = a;
        } else {
            rvalue(e);
            if (!type_is_arith(e->ty))
                error_at(loc, "invalid operand");
            if (im)
                set_expr(e, e->ty, type_is_float(e->ty) ? ir_fconst(F, type_ir(e->ty), 0.0) : ir_const(F, type_ir(e->ty), 0), 0);
        }
        return;
    }
    switch (tok.kind) {
    case T_INC:
    case T_DEC: {
        int op = tok.kind == T_INC ? T_PLUS : T_MINUS;
        next();
        unary(e);
        incdec(e, op, 0);
        return;
    }
    case T_ANDAND: {
        /* GNU: the address of a label. A label declared with __label__ gives "about here", which is all
           such labels are used for. Any other gives a small number that stands for the label: `goto *p`
           finds the label by that number, and being a constant it can sit in a static table. */
        u32 v;
        Label *l;
        next();
        if (tok.kind != T_IDENT)
            error_at(tok.loc, "expected a label name");
        l = get_label(tok.v);
        next();
        if (l->local) {
            v = ir_raw(F, OP_FRAMEADDR, IT_I64, 2, 0);
            if (F->cur)
                ir_append(F, F->cur, v);
        } else {
            if (!l->index)
                l->index = ++nlabel_index;
            v = ir_const(F, IT_I64, l->index);
        }
        set_expr(e, type_ptr(ty_void), v, 0);
        return;
    }
    case T_AMP:
        next();
        if (opt_cxx && tok.kind == T_IDENT) {
            Sym *cs = lookup(tok.v);
            if (cs && cs->cv)
                cv_lvalue = cs; /* a constant with no storage is given some for the occasion */
        }
        reg_addr_v = 0;
        in_addrof++;
        ub_amp = 1;
        cast_expr(e);
        ub_amp = 0;
        in_addrof--;
        cv_lvalue = 0;
        if (e->ty->kind == TY_FUNC) {
            e->ty = type_ptr(e->ty);
            return;
        }
        if (!e->lval || e->bitwidth)
            error_at(loc, "cannot take the address of this expression");
        if (!opt_cxx && reg_addr_v && e->v == reg_addr_v)
            error_at(loc, "address of a register variable requested");
        e->ty = type_ptr(e->ty);
        e->lval = 0;
        return;
    case T_STAR: {
        int amp = ub_amp;
        ub_amp = 0;
        next();
        cast_expr(e);
        rvalue(e);
        if (e->ty->kind != TY_PTR)
            error_at(loc, "indirection requires a pointer");
        if ((opt_san & (SAN_NULL | SAN_ALIGN)) && !(amp && ub_postfix_end()))
            ub_deref(e->v, e->ty->base, 'N', loc);
        e->ty = e->ty->base;
        e->lval = e->ty->kind != TY_FUNC;
        return;
    }
    case T_PLUS:
    case T_MINUS:
    case T_TILDE: {
        int op = tok.kind;
        next();
        cast_expr(e);
        rvalue(e);
        if (VK(e->ty) == 2 && op != T_TILDE) {
            if (op == T_MINUS)
                vec_unary(op, e);
            return;
        }
        if (VK(e->ty) == 1) {
            vec_unary(op, e);
            return;
        }
        if (!type_is_arith(e->ty) || (op == T_TILDE && !type_is_int(e->ty)))
            error_at(loc, "invalid operand to unary '%s'", tok_names[op]);
        convert(e, type_promote(e->ty));
        if (type_is_128(e->ty)) {
            /* both halves: -x is ~x + 1, the carry going up when the low half is 0 */
            if (op == T_MINUS) {
                u32 z = ir_ins(F, OP_ZEXT32, IT_I64, ir_ins(F, OP_EQ, IT_I32, e->v, K64(0)), 0);
                e->hi = I64OP(OP_ADD, ir_ins(F, OP_NOT, IT_I64, e->hi, 0), z);
                e->v = ir_ins(F, OP_NEG, IT_I64, e->v, 0);
            } else {
                e->v = ir_ins(F, OP_NOT, IT_I64, e->v, 0);
                e->hi = ir_ins(F, OP_NOT, IT_I64, e->hi, 0);
            }
            return;
        }
        it = type_ir(e->ty);
        if (op == T_MINUS) {
            u32 nins0;
            if (opt_san & SAN_SIGNED)
                ub_neg(e->ty, e->v, loc);
            nins0 = F->nins;
            e->v = ir_ins(F, type_is_float(e->ty) ? OP_FNEG : OP_NEG, it, e->v, 0);
            if (cx_fn_parse && e->v >= nins0 && F->ins[e->v].blk && type_is_int(e->ty) && !type_is_unsigned(e->ty))
                cx_signed(e->v);
        }
        else if (op == T_TILDE)
            e->v = ir_ins(F, OP_NOT, it, e->v, 0);
        return;
    }
    case T_NOT:
        next();
        cast_expr(e);
        rvalue(e);
        e->v = ir_ins(F, OP_EQ, IT_I32, to_bool(e), ir_const(F, IT_I32, 0));
        e->ty = ty_int;
        return;
    case KW(KW_EXTENSION):
        next();
        cast_expr(e);
        return;
    case KW(KW_ALIGNOF):
    case KW(KW_SIZEOF): {
        u32 saved = F->cur;
        int al = tok.kind == KW(KW_ALIGNOF);
        Type *t;
        next();
        F->cur = 0; /* the operand is not evaluated */
        if (tok.kind == T_LPAREN && is_typename(peek())) {
            next();
            if (!al) {
                /* (but the sizes in a type are: "sizeof(int[n])") */
                F->cur = saved;
                t = type_name();
                saved = F->cur;
                F->cur = 0;
            } else
                t = type_name();
            expect(T_RPAREN);
            if (tok.kind == T_LBRACE) {
                compound_literal(e, t);
                postfix_ops(e);
                t = e->ty;
            }
        } else {
            unary(e);
            if (e->bitwidth && !al)
                error_at(loc, "sizeof applied to a bit-field");
            t = e->ty;
        }
        dead_close();
        F->cur = saved;
        /* (sizeof of a function is 1 as in GNU C, without a word: gcc and clang say nothing either unless -Wpedantic,
           and curl's typecheck-gcc.h takes it in every curl_easy_setopt, git's and ultra's under -std=c23) */
        if (al && t->kind == TY_FUNC && !opt_cxx)
            error_at(loc, "_Alignof applied to a function type"); /* (6.5.4.5: a complete object type) */
        if (t->kind == TY_FUNC || t->kind == TY_VOID) {
            set_int(e, ty_ulong, 1); /* GNU */
            return;
        }
        if (!al && t->kind == TY_ARRAY && t->vslot) {
            set_expr(e, ty_ulong, ir_load(F, IT_I64, M_64, ir_slot_addr(F, t->vslot - 1, 0)), 0);
            return;
        }
        if (!type_complete(t) && !(al && t->kind == TY_ARRAY && type_complete(t->base)))
            error_at(loc, "sizeof applied to an incomplete type");
        set_int(e, ty_ulong, al ? type_align(t) : type_size(t));
        return;
    }
    }
    postfix(e);
}

static void do_cast(Expr *e, Type *t, u32 loc);

static void cast_expr(Expr *e)
{
    if (tok.kind == T_LPAREN && is_typename(peek())) {
        u32 loc = tok.loc;
        Type *t;
        next();
        if (opt_cxx) {
            /* "(T)x", but also "(T(x) + 1)" and "(T::member * 2)" */
            Sym *al = 0;
            u32 nm = 0;
            t = tok.kind == T_IDENT ? cxx_named_type() : 0;
            if (!t) {
                cxx_member = 0;
                t = declspec(0);
            }
            if (cxx_member) {
                al = (Sym *)arena_alloc(&A, sizeof(Sym));
                *al = *cxx_member;
            } else if (tok.kind == T_LBRACE) {
                al = new_sym(0, SK_TYPEDEF, t);
            } else if (tok.kind == T_LPAREN) {
                Token *pk = peek();
                if (pk->kind != T_STAR && pk->kind != T_AMP && pk->kind != T_ANDAND && pk->kind != T_RPAREN &&
                    pk->kind != T_LBRACK && !is_typename(pk))
                    al = new_sym(0, SK_TYPEDEF, t);
            }
            if (al) {
                /* not a cast: go on with a name made up for what was read */
                static u32 seq;
                char tmp[32];
                Token it;
                sprintf(tmp, "__cxx_n%u", seq++);
                al->name = intern_cstr(tmp);
                al->real = 0;
                bind(al);
                memset(&it, 0, sizeof it);
                it.kind = T_IDENT;
                it.v = al->name;
                it.loc = loc;
                replay(&it, 1);
                expr(e);
                expect(T_RPAREN);
                postfix_ops(e);
                return;
            }
            t = declarator(t, &nm);
        } else {
            t = type_name();
        }
        expect(T_RPAREN);
        if (tok.kind == T_LBRACE) {
            compound_literal(e, t);
            postfix_ops(e);
            return;
        }
        cast_expr(e);
        do_cast(e, t, loc);
        return;
    }
    unary(e);
}

static void do_cast(Expr *e, Type *t, u32 loc)
{
    {
        rvalue(e);
        if (type_is_record(t) && type_is_record(e->ty) && t->canon == e->ty->canon) {
            e->ty = t;
            return;
        }
        if (special_pair(t, e->ty)) {
            convert(e, t);
            return;
        }
        if (VK(t) == 1 && VK(e->ty) == 1 && type_size(t) == type_size(e->ty)) {
            e->ty = t->canon; /* the same bits */
            return;
        }
        if (t->kind == TY_UNION && F != const_func) {
            /* GNU: a cast to a union makes one whose member of the operand's type holds the operand */
            Field *f, *pick = 0;
            for (f = t->fields; f && !pick; f = f->next)
                if (f->ty->canon && f->ty->canon == e->ty->canon)
                    pick = f;
            for (f = t->fields; f && !pick; f = f->next)
                if (type_is_scalar(f->ty) && type_is_scalar(e->ty) && type_size(f->ty) == type_size(e->ty) &&
                    type_is_float(f->ty) == type_is_float(e->ty))
                    pick = f;
            if (pick) {
                Expr lv;
                u32 addr = new_temp(t);
                set_expr(&lv, pick->ty, addr, 1);
                assign(&lv, e);
                set_expr(e, t, addr, 1);
                return;
            }
        }
        if (t->kind != TY_VOID) {
            if (!type_is_scalar(t) || !type_is_scalar(e->ty))
                error_at(loc, "invalid cast");
            if ((type_is_float(t) && e->ty->kind == TY_PTR) || (t->kind == TY_PTR && type_is_float(e->ty)))
                error_at(loc, "invalid cast");
        }
        convert(e, t);
        return;
    }
}

static int binary_prec(int kind)
{
    if (launch_stop == 1 && (kind == T_SHR || kind == T_GT || kind == T_GE))
        return 0;
    if (launch_stop == 2 && kind == T_SHR && peek()->kind == T_GT)
        return 0;
    switch (kind) {
    case T_STAR: case T_SLASH: case T_PERCENT: return 10;
    case T_PLUS: case T_MINUS: return 9;
    case T_SHL: case T_SHR: return 8;
    case T_LT: case T_GT: case T_LE: case T_GE: return 7;
    case T_EQ: case T_NE: return 6;
    case T_AMP: return 5;
    case T_CARET: return 4;
    case T_PIPE: return 3;
    case T_ANDAND: return 2;
    case T_OROR: return 1;
    }
    return 0;
}

static void binary(Expr *e, int minprec)
{
    cast_expr(e);
    for (;;) {
        int op = tok.kind, prec = binary_prec(op), k = e->konst;
        u32 loc = tok.loc;
        Expr r;
        if (prec == 0 || prec < minprec)
            return;
        next();
        rvalue(e);
        if (op == T_ANDAND || op == T_OROR) {
            u32 l = to_bool(e), slot, rhs, end, saved;
            u64 c;
            if (ir_is_const(F, l, &c)) {
                int decided = op == T_ANDAND ? c == 0 : c != 0;
                saved = F->cur;
                if (decided)
                    F->cur = 0;
                cx_dead += decided;
                binary(&r, prec + 1);
                rvalue(&r);
                rhs = to_bool(&r);
                cx_dead -= decided;
                if (decided) {
                    dead_close();
                    F->cur = saved;
                    set_int(e, ty_int, op == T_OROR);
                } else {
                    set_expr(e, ty_int, rhs, 0);
                }
                e->konst = (u8)(k && r.konst);
                continue;
            }
            slot = new_temp(ty_int);
            rhs = ir_new_block(F);
            end = ir_new_block(F);
            ir_store(F, M_32, slot, ir_const(F, IT_I32, op == T_OROR));
            if (op == T_ANDAND)
                ir_br(F, l, rhs, end);
            else
                ir_br(F, l, end, rhs);
            F->cur = rhs;
            binary(&r, prec + 1);
            rvalue(&r);
            ir_store(F, M_32, slot, to_bool(&r));
            ir_jmp(F, end);
            F->cur = end;
            set_expr(e, ty_int, ir_load(F, IT_I32, M_32, slot), 0);
            continue;
        }
        binary(&r, prec + 1);
        rvalue(&r);
        binop(op, e, &r, loc);
        e->konst = (u8)(k && r.konst);
    }
}

static int is_assign_op(int k)
{
    switch (k) {
    case T_ASSIGN: case T_MULEQ: case T_DIVEQ: case T_MODEQ: case T_ADDEQ: case T_SUBEQ: case T_SHLEQ:
    case T_SHREQ: case T_ANDEQ: case T_XOREQ: case T_OREQ:
        return 1;
    }
    return 0;
}

/* C++: the expression being read is bound to a reference, so of "c ? a : b" with two objects it is the
   object that is wanted. Only the outermost conditional (and those that are its arms) sees it set. */
static int ref_bind;

/* x86-64 host: a vector chosen by ?: is copied into one temporary in each arm (which becomes a value), not chosen by
   its address: the address left both arms in memory and the result a load through a pointer (MCC_NOCONDVEC) */
static int condvec_on(void)
{
    static int on = -1;
    if (on < 0)
        on = getenv("MCC_NOCONDVEC") == 0;
    return on;
}

static void cond_expr(Expr *e)
{
    Expr a, b, la, lb;
    Type *t;
    u32 c, loc, tb, eb, end, ta, tbend, slot = 0, saved;
    u64 cv;
    int is_const, kc, want = ref_bind;

    ref_bind = 0;
    binary(e, 1);
    if (tok.kind != T_QUESTION)
        return;
    loc = tok.loc;
    next();
    rvalue(e);
    a = *e;
    kc = e->konst;
    c = to_bool(e);
    is_const = ir_is_const(F, c, &cv);
    saved = F->cur;
    tb = ir_new_block(F);
    eb = ir_new_block(F);
    end = ir_new_block(F);
    if (is_const) {
        if (!cv)
            F->cur = 0;
    } else {
        if (cx_pass)
            cx_branch(F->nins, c, tb, eb, end, saved); /* (nothing is placed: cx.c is told of the choice) */
        ir_br(F, c, tb, eb);
        F->cur = tb;
    }
    la.lval = 0;
    if (tok.kind != T_COLON) { /* GNU: "a ?: b" is a if a is true */
        ref_bind = want;
        cx_dead += is_const && !cv;
        expr(&a);
        ref_bind = 0;
        la = a;
        rvalue(&a);
        cx_dead -= is_const && !cv;
    }
    if (is_const && !cv)
        dead_close();
    ta = F->cur;
    expect(T_COLON);
    if (is_const)
        F->cur = cv ? 0 : saved;
    else
        F->cur = eb;
    ref_bind = want;
    cx_dead += is_const && cv;
    cond_expr(&b);
    lb = b;
    rvalue(&b);
    cx_dead -= is_const && cv;
    if (is_const && cv)
        dead_close();
    tbend = F->cur;
    if (opt_cxx && la.lval && lb.lval && !la.bitwidth && !lb.bitwidth && la.ty->kind != TY_ARRAY &&
        la.ty->kind != TY_FUNC && type_compatible(unqual(la.ty), unqual(lb.ty)) &&
        (want || is_assign_op(tok.kind) || (tok.kind == T_RPAREN && is_assign_op(peek()->kind)))) {
        /* C++: assigned to, so it is the object that is chosen, not its value */
        if (is_const) {
            F->cur = cv ? ta : tbend;
            *e = cv ? la : lb;
            return;
        }
        slot = new_temp(type_ptr(la.ty));
        F->cur = ta;
        ir_store(F, M_64, slot, la.v);
        ir_jmp(F, end);
        F->cur = tbend;
        ir_store(F, M_64, slot, lb.v);
        ir_jmp(F, end);
        F->cur = end;
        set_expr(e, la.ty, ir_load(F, IT_I64, M_64, slot), 1);
        return;
    }

    if (type_is_arith(a.ty) && type_is_arith(b.ty))
        t = type_usual(a.ty, b.ty);
    else if (a.ty->kind == TY_VOID || b.ty->kind == TY_VOID)
        t = ty_void;
    else if (a.ty->kind == TY_PTR && is_null_const(&b) && !NULL_QUAL(b))
        t = a.ty;
    else if (b.ty->kind == TY_PTR && is_null_const(&a) && !NULL_QUAL(a))
        t = b.ty;
    else if (a.ty->kind == TY_PTR && b.ty->kind == TY_PTR) {
        /* a pointer to the type both point to (void if one does: a null pointer constant was dealt with above),
           with the qualifiers of both: "c ? (volatile long *)p : (const long *)q" is a const volatile long * */
        int qa = a.ty->base->quals & (Q_CONST | Q_VOLATILE), qb = b.ty->base->quals & (Q_CONST | Q_VOLATILE);
        ptr_pair(a.ty, b.ty, 1, loc, "conditional expression");
        t = a.ty->base->kind == TY_VOID ? a.ty : b.ty->base->kind == TY_VOID ? b.ty : a.ty;
        if (!opt_cxx && (t->base->quals & (Q_CONST | Q_VOLATILE)) != (qa | qb))
            t = type_ptr(type_qual(t->base, t->base->quals | qa | qb));
    }
    else if (type_is_record(a.ty) && type_is_record(b.ty) && a.ty->canon == b.ty->canon)
        t = a.ty;
    else {
        error_at(loc, "incompatible operands to '?:'");
        return;
    }
    if (is_const) {
        /* only one arm is live; convert it where it was evaluated */
        F->cur = cv ? ta : tbend;
        if (cv) {
            convert(&a, t);
            *e = a;
        } else {
            convert(&b, t);
            *e = b;
        }
        if (cv)
            F->cur = ta;
        e->konst = (u8)(kc && a.konst && b.konst);
        return;
    }
    if ((cur_fn_dev && !opt_nocondrec && type_is_record(t) && !VK(t) && !type_is_128(t) && type_size(t) <= 64) ||
        (!cur_fn_dev && opt_arch == ARCH_X64 && VK(t) == 1 && condvec_on())) {
        /* device code: a record chosen by ?: is copied into a temporary in each arm, not chosen by its address. The
           address of one (a load from shared memory, a local made for make_float2(...)) left the local in memory and
           every read a generic load through the chosen pointer; a copy is split into values (lp_s2.cu:166, the GroupNorm
           bank of a plane: 10836 SASS instructions, nvcc 1186). MCC_NOCONDREC: the address */
        slot = new_temp(t);
        F->cur = ta;
        emit_mem(OP_MEMCPY, slot, a.v, type_size(t), type_align(t));
        ir_jmp(F, end);
        F->cur = tbend;
        emit_mem(OP_MEMCPY, slot, b.v, type_size(t), type_align(t));
        ir_jmp(F, end);
        F->cur = end;
        set_expr(e, t, slot, 0);
        return;
    }
    if (t->kind != TY_VOID)
        slot = new_temp(type_is_record(t) ? type_ptr(t) : t);
    F->cur = ta;
    convert(&a, t);
    if (slot) {
        if (type_is_record(t))
            ir_store(F, M_64, slot, a.v);
        else
            store_val(t, slot, a.v);
        if (type_is_128(t))
            ir_store(F, M_64, ir_ins(F, OP_ADD, IT_I64, slot, ir_const(F, IT_I64, 8)), a.hi);
    }
    ir_jmp(F, end);
    F->cur = tbend;
    convert(&b, t);
    if (slot) {
        if (type_is_record(t))
            ir_store(F, M_64, slot, b.v);
        else
            store_val(t, slot, b.v);
        if (type_is_128(t))
            ir_store(F, M_64, ir_ins(F, OP_ADD, IT_I64, slot, ir_const(F, IT_I64, 8)), b.hi);
    }
    ir_jmp(F, end);
    F->cur = end;
    if (slot)
        set_expr(e, t, type_is_record(t) ? ir_load(F, IT_I64, M_64, slot) : load_val(t, slot), 0);
    else
        set_expr(e, t, 0, 0);
    if (slot && type_is_128(t))
        e->hi = ir_load(F, IT_I64, M_64, ir_ins(F, OP_ADD, IT_I64, slot, ir_const(F, IT_I64, 8)));
}

static void assign_expr(Expr *e)
{
    int op;
    u32 loc;
    Expr r, lv;
    cond_expr(e);
    loc = tok.loc;
    switch (tok.kind) {
    case T_ASSIGN:
        need_modifiable(e, loc, "assignment to");
        next();
        if (opt_cxx && tok.kind == T_LBRACE && e->lval)
            compound_literal(&r, unqual(e->ty)); /* x = {...}: a value of x's type */
        else
            assign_expr(&r);
        rvalue(&r);
        assign(e, &r);
        return;
    case T_MULEQ: op = T_STAR; break;
    case T_DIVEQ: op = T_SLASH; break;
    case T_MODEQ: op = T_PERCENT; break;
    case T_ADDEQ: op = T_PLUS; break;
    case T_SUBEQ: op = T_MINUS; break;
    case T_SHLEQ: op = T_SHL; break;
    case T_SHREQ: op = T_SHR; break;
    case T_ANDEQ: op = T_AMP; break;
    case T_XOREQ: op = T_CARET; break;
    case T_OREQ: op = T_PIPE; break;
    default:
        return;
    }
    need_modifiable(e, loc, "assignment to");
    next();
    need_lvalue(e);
    if (atomic_lvalue(e)) {
        assign_expr(&r);
        rvalue(&r);
        atomic_rmw(e, op, &r, loc, 0);
        return;
    }
    lv = *e;
    /* the right side first, then the old value of the left: the language leaves the order open, but gcc and clang read
       the left side last, and "x |= f ()" with an f that changes x is written against that (gcc PR c/58943) */
    assign_expr(&r);
    rvalue(&r);
    rvalue(e);
    binop(op, e, &r, loc);
    assign(&lv, e);
    *e = lv;
}

static void expr(Expr *e)
{
    assign_expr(e);
    while (accept(T_COMMA)) {
        assign_expr(e);
        rvalue(e);
        e->konst = 0;
    }
}

/* Constant expressions are evaluated by the IR folder. */
static i64 const_int_expr(void)
{
    Expr e;
    u64 v = 0;
    u32 loc = tok.loc, saved = F->cur;
    F->cur = 0;
    cx_required++;
    cond_expr(&e);
    rvalue(&e);
    cx_required--;
    dead_close();
    F->cur = saved;
    if (!type_is_int(e.ty) || !ir_is_const(F, e.v, &v))
        error_at(loc, "integer constant expression required");
    if (type_ir(e.ty) == IT_I32) /* the value, whatever the IR keeps above it: 0x80000000 is not negative */
        v = type_is_unsigned(e.ty) ? (u64)(u32)v : (u64)(i64)(i32)(u32)v;
    return (i64)v;
}

/* ---- declarations ---- */

static Tag *find_tag(u32 name)
{
    Tag *t = name < names_cap ? tags[name] : 0;
    while (t && hide.n && hidden(t->level))
        t = t->shadow;
    return t;
}

static Tag *bind_tag(u32 name, Type *ty)
{
    Tag *t = (Tag *)arena_alloc(&A, sizeof(Tag));
    names_reserve(name);
    t->name = name;
    t->ty = ty;
    t->level = level;
    t->def_loc = 0;
    t->shadow = tags[name];
    tags[name] = t;
    t->scope_next = scopes[level].tags;
    scopes[level].tags = t;
    return t;
}

static void static_assert_decl(void);
static void static_init(Sym *s);
static void ctor_decl(Type *t);
static Type *rec_resume; /* C++: the type whose body the next record_spec() reads */
static Type *record_spec(void);
static Type *inst_rec; /* C++: the type the next record specifier named inst_rec_name defines */
static u32 inst_rec_name;

/* C++: reads the constant initializer after an '='; 1 if it gave s a value known here. */
static int cv_parse(Sym *s, Type *ty)
{
    Expr e;
    u32 saved = F->cur;
    u64 iv = 0;
    double fv = 0;
    F->cur = 0;
    assign_expr(&e);
    rvalue(&e);
    if (type_is_scalar(ty) && type_is_scalar(e.ty))
        convert(&e, unqual(ty));
    dead_close();
    F->cur = saved;
    if ((type_is_int(ty) && ir_is_const(F, e.v, &iv)) || (ty->kind == TY_PTR && ir_is_const(F, e.v, &iv) && !iv)) {
        s->cv = 1;
        s->val = (i64)iv;
        return 1;
    }
    if (type_is_float(ty) && ir_is_fconst(F, e.v, &fv)) {
        s->cv = 2;
        s->fval = fv;
        return 1;
    }
    return 0;
}

/* using namespace N;  using N::name;  using Name = type;   cls: the class it is a member of, if any */
static void cxx_using(void *cls)
{
    next();
    if (tok.kind == T_IDENT && peek()->kind == T_ASSIGN) {
        u32 name = tok.v;
        Sym *s;
        next();
        next();
        s = new_sym(name, SK_TYPEDEF, type_name());
        bind(s);
        if (cls)
            cs_add(cls, s);
    } else {
        while (tok.kind != T_SEMI && tok.kind != T_EOF)
            next();
    }
    expect(T_SEMI);
}

/* C++: the static members and member types that follow these declaration specifiers. */
static void class_statics(void *cls, Type *base, int storage)
{
    Attr at0 = ds_attr;
    int is_cx = ds_constexpr;
    for (;;) {
        u32 name = 0, loc = tok.loc;
        Type *ty;
        Sym *s;
        memset(&dcl_attr, 0, sizeof dcl_attr);
        last_pdef = 0;
        ty = declarator(base, &name);
        if (!name)
            error_at(loc, "expected a member name");
        if (ty->kind == TY_FUNC && storage != KW(KW_TYPEDEF)) {
            /* a static member function: a function of its own, which sees the other members */
            Sym *old = cs_find(cls, name);
            Attr at = at0;
            char nm[300];
            u32 tag = ((Type *)cls)->tag;
            sprintf(nm, "%.120s_c%u_%.120s", tag ? intern_str(tag) : "anon", cs_get(cls, 1)->id, intern_str(name));
            at.flags |= dcl_attr.flags;
            decl_suffix(&at);
            s = new_sym(name, SK_VAR, ty);
            s->asmname = mg_func(intern_cstr(nm), 0, 0, ty);
            s->is_static = 1;
            s->is_cx = (u8)is_cx;
            s->itm = cinst_t;
            s->iti = cinst_ti;
            s->pdef = last_pdef;
            s->npdef = last_npdef;
            last_pdef = 0;
            sym_attrs(s, &at, 1, 0);
            if (old && old->kind == SK_VAR && old->ty->kind == TY_FUNC)
                s->over = old;
            bind(s);
            cs_add(cls, s);
            if (tok.kind == T_LBRACE) {
                Pend *pd;
                u32 nb;
                Token *body = grab_balanced(&nb);
                if (is_cx) {
                    s->body = body;
                    s->nbody = nb;
                }
                pd = pend_add(cinst_t, cinst_ti, 0, s);
                pd->mbody = body;
                pd->nmbody = nb;
                return;
            }
            if (!accept(T_COMMA))
                break;
            continue;
        }
        if (storage == KW(KW_TYPEDEF)) {
            s = new_sym(name, SK_TYPEDEF, ty);
        } else {
            s = new_sym(name, SK_VAR, ty);
            if (tok.kind != T_ASSIGN)
                error_at(loc, "a static member needs its value in the class");
            if (type_is_scalar(ty)) {
                next();
                if (!cv_parse(s, ty))
                    error_at(loc, "the value of a static member must be a constant");
                s->ty = unqual(ty);
            } else {
                s->is_static = 1;
                s->objsym = obj_add_sym(O, 0, SEC_UNDEF, 0, 0);
                sym_align(s->objsym, ty);
                next();
                static_init(s);
            }
        }
        bind(s);
        cs_add(cls, s);
        if (!accept(T_COMMA))
            break;
    }
    expect(T_SEMI);
}

/* C23 6.7.2.3p4 (tag compatibility): two definitions of one tag in one scope are one type when their members
   agree one by one in name, type, width and place, and so do the sizes and alignments. */
static int same_member_type(Type *x, Type *y, Type *a, Type *b)
{
    if ((x->quals ^ y->quals) & ~Q_PUN)
        return 0;
    if (x->kind == TY_PTR && y->kind == TY_PTR)
        return same_member_type(x->base, y->base, a, b);
    if (x->kind == TY_ARRAY && y->kind == TY_ARRAY)
        return x->len == y->len && x->complete == y->complete && same_member_type(x->base, y->base, a, b);
    if (type_is_record(x) && type_is_record(y) && (x->canon ? x->canon : x) == a && (y->canon ? y->canon : y) == b)
        return 1; /* (the second definition's pointers to itself) */
    return type_compatible(x, y);
}

static int same_record(Type *a, Type *b)
{
    Field *f, *g;
    a = a->canon ? a->canon : a;
    b = b->canon ? b->canon : b;
    if (a->kind != b->kind || a->size != b->size || a->align != b->align)
        return 0;
    for (f = a->fields, g = b->fields; f && g; f = f->next, g = g->next)
        if (f->name != g->name || f->bitwidth != g->bitwidth || f->off != g->off || f->bitoff != g->bitoff ||
            !same_member_type(f->ty, g->ty, a, b))
            return 0;
    return !f && !g;
}

static Type *record_spec(void)
{
    int kind = tok.kind == KW(KW_STRUCT) ? TY_STRUCT : TY_UNION;
    u32 name = 0, loc = tok.loc;
    Tag *tag = 0;
    Type *t;
    Field *head = 0, **tail = &head;
    Attr at;
    Type *redef_of = 0; /* C23: the type this second definition of the tag must agree with */
    u32 redef_tag_loc = 0;

    memset(&at, 0, sizeof at);
    if (rec_resume) {
        /* C++: the body of an explicit specialization, whose head has been read */
        t = rec_resume;
        rec_resume = 0;
        kind = t->kind;
        name = t->tag;
        goto body;
    }
    next();
    attributes(&at);
    if (tok.kind == T_IDENT && inst_rec && tok.v == inst_rec_name) {
        /* C++: the class a template is being instantiated as */
        name = tok.v;
        next();
        t = inst_rec;
        inst_rec = 0;
    } else if (tok.kind == T_IDENT) {
        name = tok.v;
        next();
        tag = find_tag(name);
        if (tok.kind == T_LBRACE || tok.kind == T_SEMI) {
            if (tag && tag->level != level)
                tag = 0; /* a new type in this scope */
        }
        if (!tag)
            tag = bind_tag(name, type_record(kind, name));
        t = tag->ty;
        if (t->kind != kind && !opt_cxx)
            error_at(loc, "'%s' declared as a different kind of tag", intern_str(name));
    } else {
        t = type_record(kind, 0);
        if (tok.kind != T_LBRACE)
            error_at(loc, "expected a tag or '{'");
    }
body:
    if (!accept(T_LBRACE))
        return t;
    if (t->complete) {
        /* (the same tokens read again, a loop's condition or body that is read once for each copy made of it:
           "while (sizeof(struct s { int a; }) > n)": the same declaration, a new type each time) */
        if (!tag || opt_cxx || (tag->def_loc != loc && !opt_c23))
            error_at(loc, "redefinition of '%s'", intern_str(name));
        if (tag->def_loc != loc) {
            redef_of = t; /* C23 6.7.2.3: again with the same members, it is the same type */
            redef_tag_loc = tag->def_loc;
        }
        tag = bind_tag(name, type_record(kind, name));
        t = tag->ty;
    }
    if (tag)
        tag->def_loc = loc;
    if (opt_cxx)
        push_scope(); /* where the members that are constants and types can be seen by the rest of the body */
    while (tok.kind != T_RBRACE) {
        Type *base;
        Attr fa0;
        int storage = 0;
        if (accept(T_SEMI))
            continue;
        if (tok.kind == KW(KW_STATIC_ASSERT)) {
            static_assert_decl();
            continue;
        }
        if (opt_cxx && tok.kind == T_IDENT && !lookup(tok.v)) {
            if ((tok.v == id_public || tok.v == id_private || tok.v == id_protected) && peek()->kind == T_COLON) {
                next();
                next();
                continue;
            }
            if (tok.v == id_using) {
                cxx_using(t->canon);
                continue;
            }
        }
        base = opt_cxx ? declspec(&storage) : declspec(0);
        fa0 = ds_attr;
        if (opt_cxx && (storage || ds_constexpr)) {
            class_statics(t->canon, base, storage);
            continue;
        }
        if (opt_cxx && tok.kind == T_LPAREN && type_is_record(base) && base->canon == t->canon) {
            ctor_decl(t);
            continue;
        }
        for (;;) {
            Field *f = (Field *)arena_alloc(&A, sizeof(Field));
            u32 fname = 0;
            Type *ft = base;
            Attr fa = fa0;
            f->loc = tok.loc;
            if (tok.kind != T_COLON && tok.kind != T_SEMI)
                ft = declarator(base, &fname);
            else if (tok.kind == T_SEMI && !type_is_record(base) && !opt_cxx)
                error_at(tok.loc, "declaration declares no member");
            else if (opt_cxx && tok.kind == T_SEMI && !(type_is_record(base) && !base->canon->tag))
                break; /* a nested type or an enumeration, not a member */
            if (opt_cxx && (ft->kind == TY_FUNC || tok.kind == T_ASSIGN || tok.kind == T_LBRACE))
                error_at(tok.loc, "C++ member functions and member initializers are not supported");
            decl_suffix(&fa);
            f->name = fname;
            if (accept(T_COLON)) {
                i64 w = const_int_expr();
                if (!type_is_int(ft) || w < 0 || (u64)w > type_size(ft) * 8)
                    error_at(tok.loc, "invalid bit-field");
                if (unqual(ft)->kind == TY_BOOL && w > 1)
                    error_at(tok.loc, "width of bit-field '%s' (%d) exceeds the width of its type bool (1)",
                             fname ? intern_str(fname) : "(unnamed)", (int)w);
                if (w == 0 && fname)
                    error_at(tok.loc, "the bit-field '%s' has width 0: only an unnamed one may", intern_str(fname));
                if (w == 0)
                    f->bitoff = 255;
                f->bitwidth = (u8)w;
                decl_suffix(&fa);
            } else if (ft->kind == TY_ARRAY && !ft->complete && type_complete(ft->base)) {
                ; /* flexible array member: no size of its own */
            } else if (!type_complete(ft) || ft->kind == TY_FUNC) {
                error_at(tok.loc, "member has an incomplete type");
            }
            f->ty = fa.mode ? attr_type(ft, &fa) : ft;
            f->packed = (fa.flags & AT_PACKED) != 0;
            f->align = fa.align;
            *tail = f;
            tail = &f->next;
            if (!accept(T_COMMA))
                break;
        }
        expect(T_SEMI);
    }
    next();
    if (opt_cxx) {
        Tag *nt;
        for (nt = scopes[level].tags; nt; nt = nt->scope_next)
            if (nt->name && !cs_find(t->canon, nt->name))
                cs_add(t->canon, new_sym(nt->name, SK_TYPEDEF, nt->ty)); /* Class::Nested */
        pop_scope();
    }
    attributes(&at);
    if (!opt_cxx && kind == TY_STRUCT) {
        /* a flexible array member is the last member of a structure (C23 6.7.2.1p3; one with no other named member is
           accepted, as gcc and clang do without -pedantic) */
        Field *f;
        for (f = head; f; f = f->next)
            if (f->ty->kind == TY_ARRAY && !f->ty->complete && !f->bitwidth && f->next)
                error_at(f->loc, "flexible array member '%s' not at the end of the structure",
                         f->name ? intern_str(f->name) : "(unnamed)");
    }
    fields_unique(head);
    type_layout(t, head, (at.flags & AT_PACKED) != 0, at.align);
    if (at.flags & AT_GUARD)
        t->canon->guard = 1;
    if (redef_of) {
        if (!same_record(redef_of, t))
            error_note(loc, redef_tag_loc, "the first definition is here", "redefinition of '%s' with other members",
                       intern_str(name));
        tag->ty = redef_of;
        tag->def_loc = redef_tag_loc;
        t = redef_of;
    }
    return t;
}

static Type *enum_spec(void)
{
    i64 val = 0, lo = 0, hi = 0;
    Attr at;
    Tag *tag = 0;
    Type *base = ty_int;
    int scoped = 0, fixed = 0, fresh = 1;
    memset(&at, 0, sizeof at);
    next();
    attributes(&at);
    if (opt_cxx && (tok.kind == KW(KW_STRUCT) || (tok.kind == T_IDENT && tok.v == id_class && !lookup(tok.v)))) {
        scoped = 1; /* enum class: the enumerators are reached through the type's name only */
        next();
    }
    if (tok.kind == T_IDENT) {
        tag = find_tag(tok.v);
        if (!tag || (opt_cxx && tag->level != level))
            tag = bind_tag(tok.v, ty_int);
        else
            fresh = 0; /* named before ("enum e;", GNU): it has been taken for an int since, and stays one */
        next();
    }
    /* (C23 has the fixed type too: "enum e : unsigned char { A, B }"; in a record "enum e : 3" is still a bit-field
       without a name, a width starts with no type) */
    if ((opt_cxx || (tok.kind == T_COLON && is_declstart(peek()))) && accept(T_COLON)) {
        base = unqual(declspec(0));
        if (!type_is_int(base))
            error_at(tok.loc, "the type under an enumeration must be an integer type");
        if (tag)
            tag->ty = base;
        fixed = 1;
    } else if (tag) {
        base = tag->ty;
    }
    if (!accept(T_LBRACE))
        return base;
    if (!opt_cxx && !fixed)
        base = ty_int; /* (the enumerators are ints; the type itself is settled below) */
    while (tok.kind != T_RBRACE) {
        Sym *s, *again = 0;
        if (tok.kind != T_IDENT)
            error_at(tok.loc, "expected enumerator name");
        s = new_sym(tok.v, SK_ENUM, base);
        if (!opt_cxx && !scoped) {
            /* an identifier declared twice in one scope (C23 6.7p3): another enumerator, a variable, a function or a
               typedef - but the same enumerator read again (a loop's condition copied: its tokens, its place), and
               in C23 a tagged enumeration defined again with the same enumerators (6.7.2.3p4: checked by value
               below) */
            Sym *old = lookup(tok.v);
            if (old && old->level == level && old->kind == SK_ENUM && opt_c23 && tag && !fresh && tag->level == level)
                again = old;
            else if (old && old->level == level && !(old->kind == SK_ENUM && old->loc == s->loc))
                error_note(tok.loc, old->loc, "the first declaration of it is here", "redeclaration of '%s'",
                           intern_str(tok.v));
        }
        next();
        attributes(&at);
        if (accept(T_ASSIGN))
            val = const_int_expr();
        if (base == ty_int && !fixed && val != (i64)(i32)val)
            s->ty = val == (i64)(u32)val ? ty_uint : ty_long; /* GNU: a constant too big for int */
        if (val < lo)
            lo = val;
        if (val > hi)
            hi = val;
        s->val = val++;
        if (again) {
            if (again->val != s->val)
                error_note(s->loc, again->loc, "the first declaration of it is here",
                           "redeclaration of '%s' with another value", intern_str(s->name));
        } else if (!scoped)
            bind(s);
        if (opt_cxx && tag)
            cs_add(tag, s);
        if (!accept(T_COMMA))
            break;
    }
    expect(T_RBRACE);
    attributes(&at);
    if (!opt_cxx && !fixed && fresh) {
        /* C leaves the type under an enumeration to the implementation, and this is the choice of gcc and clang that
           programs are written against: unsigned int if no enumerator is negative, else int; 64 bits if 32 do not
           hold them all. So "enum tree_code code : 8" holds 0 to 255 (c-testsuite 00218: 149 was read back as -107). */
        base = lo < 0 ? (lo == (i64)(i32)lo && hi == (i64)(i32)hi ? ty_int : ty_long)
                      : hi == (i64)(u32)hi ? ty_uint : ty_ulong;
        if (tag)
            tag->ty = base;
    }
    return base;
}

static int ds_auto; /* set by declspec: the declared type comes from the initializer */
static int ds_constexpr; /* set by declspec: C++ constexpr */
static Sym *cxx_member; /* set by cxx_named_type: the name ended in this member, which is not a type */
static Type *tmpl_class_use(Sym *s);

/* C++: the type a name stands for: a typedef, a class or enumeration by its tag, a class template with its
   arguments, then any members after "::". Returns 0, having read nothing, if the identifier is not a type. */
static Type *cxx_named_type(void)
{
    Sym *s;
    Tag *tag;
    Type *ty;
    void *key = 0;
    u32 loc = tok.loc;
    cxx_member = 0;
    if (tok.kind != T_IDENT)
        return 0;
    s = lookup(tok.v);
    if (!s && tok.v == id_typename) {
        next();
        if (tok.kind != T_IDENT)
            error_at(loc, "expected a type name");
        s = lookup(tok.v);
    }
    if (!s && tok.v == id_decltype) {
        Expr e;
        u32 saved = F->cur;
        next();
        expect(T_LPAREN);
        F->cur = 0; /* the operand is not evaluated */
        expr(&e);
        dead_close();
        F->cur = saved;
        expect(T_RPAREN);
        ty = e.ty;
    } else if (s && s->kind == SK_TYPEDEF) {
        ty = s->ty;
        next();
    } else if (s && s->kind == SK_TEMPLATE && s->is_ctmpl) {
        next();
        ty = tmpl_class_use(s);
    } else if (!s && (tag = find_tag(tok.v)) != 0) {
        ty = tag->ty;
        if (!type_is_record(ty))
            key = tag;
        next();
    } else {
        return 0;
    }
    while (tok.kind == T_SCOPE) {
        Sym *m;
        next();
        if (tok.kind != T_IDENT)
            error_at(tok.loc, "expected a member name after '::'");
        if (!key && type_is_record(ty))
            key = ty->canon;
        m = key ? cs_find(key, tok.v) : 0;
        if (!m)
            error_at(tok.loc, "the type has no member '%s'", intern_str(tok.v));
        next();
        if (m->kind != SK_TYPEDEF) {
            cxx_member = m;
            break;
        }
        ty = m->ty;
        key = 0;
    }
    return ty;
}

/* The type of the initializer that follows the current '=', which stays the current token. */
static Type *auto_type(void)
{
    Expr e;
    u32 saved = F->cur, n;
    Token *ct;
    if (tok.kind != T_ASSIGN)
        error_at(tok.loc, "a declaration with an inferred type needs an initializer");
    rec_start();
    next();
    F->cur = 0; /* a dry run; the tokens are read again for the real thing */
    assign_expr(&e);
    rvalue(&e);
    dead_close();
    F->cur = saved;
    n = nrec - 1 - (has_ptok ? 1 : 0);
    ct = rec_stop(n);
    replay(ct, n);
    return unqual(e.ty);
}

static Type *declspec(int *storage)
{
    Type *ty = 0;
    int quals = 0, seen = 0;
    int n_void = 0, n_char = 0, n_short = 0, n_int = 0, n_long = 0, n_float = 0, n_double = 0, n_signed = 0,
        n_unsigned = 0, n_bool = 0, n_128 = 0, is_inline = 0, is_auto = 0, is_complex = 0, is_cx = 0, tls = 0, restr = 0,
        noret = 0;
    u32 loc = tok.loc, alignas_min = 0;
    Attr at;

    memset(&at, 0, sizeof at);
    if (storage)
        *storage = 0;
    for (;;) {
        switch (tok.kind) {
        case KW(KW_EXTENSION): next(); continue;
        case KW(KW_RESTRICT): restr = 1; next(); continue;
        case KW(KW_INLINE): is_inline = 1; next(); continue;
        case KW(KW_NORETURN): at.flags |= AT_NORETURN; noret = 1; next(); continue;
        case KW(KW_ATTRIBUTE): attributes(&at); continue;
        case KW(KW_BOOL): n_bool++; break;
        case KW(KW_INT128): n_128++; break;
        case KW(KW_AUTO_TYPE): is_auto = 1; next(); continue;
        case KW(KW_TYPEOF): {
            if (seen)
                error_at(tok.loc, "invalid type specifier");
            next();
            expect(T_LPAREN);
            if (is_typename(&tok)) {
                ty = type_name();
            } else {
                Expr e;
                u32 saved = F->cur;
                F->cur = 0; /* the operand is not evaluated */
                expr(&e);
                dead_close();
                F->cur = saved;
                ty = e.ty;
            }
            expect(T_RPAREN);
            seen = 1;
            continue;
        }
        case KW(KW_TYPEDEF): case KW(KW_EXTERN): case KW(KW_STATIC): case KW(KW_AUTO): case KW(KW_REGISTER):
            if (!storage || *storage)
                error_at(tok.loc, "unexpected storage class");
            *storage = tok.kind;
            next();
            continue;
        case KW(KW_CONST): quals |= Q_CONST; next(); continue;
        case KW(KW_VOLATILE): quals |= Q_VOLATILE; next(); continue;
        case KW(KW_THREAD_LOCAL): tls = 1; next(); continue;
        case KW(KW_ATOMIC):
            next();
            if (tok.kind == T_LPAREN) { /* _Atomic(type) */
                if (seen)
                    error_at(tok.loc, "invalid type specifier");
                next();
                ty = type_qual(type_name(), Q_ATOMIC);
                expect(T_RPAREN);
                seen = 1;
            } else {
                quals |= Q_ATOMIC;
            }
            continue;
        case KW(KW_VOID): n_void++; break;
        case KW(KW_CHAR): n_char++; break;
        case KW(KW_SHORT): n_short++; break;
        case KW(KW_INT): n_int++; break;
        case KW(KW_LONG): n_long++; break;
        case KW(KW_FLOAT): n_float++; break;
        case KW(KW_DOUBLE): n_double++; break;
        case KW(KW_SIGNED): n_signed++; break;
        case KW(KW_UNSIGNED): n_unsigned++; break;
        case KW(KW_STRUCT):
        case KW(KW_UNION):
            if (seen)
                error_at(tok.loc, "invalid type specifier");
            ty = record_spec();
            seen = 1;
            continue;
        case KW(KW_ENUM):
            if (seen)
                error_at(tok.loc, "invalid type specifier");
            ty = enum_spec();
            seen = 1;
            continue;
        case T_IDENT: {
            Sym *s = lookup(tok.v);
            if (!s && tok.v == id_complex) {
                is_complex = 1;
                next();
                continue;
            }
            if (!s && (tok.v == id_alignas || tok.v == id_alignas2)) {
                u32 al;
                next();
                expect(T_LPAREN);
                if (is_typename(&tok))
                    al = type_align(type_name());
                else
                    al = (u32)const_int_expr();
                expect(T_RPAREN);
                if (al > at.align)
                    at.align = al;
                if (al && (!alignas_min || al < alignas_min))
                    alignas_min = al;
                continue;
            }
            if ((opt_c23 || opt_cxx) && !s && tok.v == id_constexpr) {
                is_cx = 1;
                quals |= Q_CONST;
                next();
                continue;
            }
            if (opt_cxx && !s) {
                if (tok.v == id_mutable || tok.v == id_explicit || tok.v == id_friend || tok.v == id_virtual) {
                    next();
                    continue;
                }
                if (tok.v == id_class) {
                    tok.kind = KW(KW_STRUCT);
                    continue;
                }
            }
            if (seen)
                goto done;
            if (opt_cxx) {
                Type *nt = cxx_named_type();
                if (nt) {
                    if (cxx_member)
                        error_at(loc, "'%s' is not a type", intern_str(cxx_member->name));
                    ty = nt;
                    seen = 1;
                    continue;
                }
            }
            if (!s && (tok.v == id_float16 || tok.v == id_bf16)) {
                ty = tok.v == id_float16 ? ty_float16 : ty_bf16;
                seen = 1;
                next();
                continue;
            }
            if (!s || s->kind != SK_TYPEDEF)
                goto done;
            ty = s->ty;
            seen = 1;
            next();
            continue;
        }
        default:
            goto done;
        }
        if (ty)
            error_at(tok.loc, "invalid type specifier");
        seen = 1;
        next();
    }
done:
    /* C23: auto with no type specifier asks for the type of the initializer */
    if ((opt_c23 || opt_cxx) && storage && *storage == KW(KW_AUTO) && !ty &&
        !(n_void + n_char + n_short + n_int + n_long + n_float + n_double + n_signed + n_unsigned + n_bool + n_128)) {
        is_auto = 1;
        *storage = 0;
    }
    ds_auto = is_auto;
    if (!ty && !is_auto && !is_complex && !opt_cxx && opt_c99 &&
        !(n_void + n_char + n_short + n_int + n_long + n_float + n_double + n_signed + n_unsigned + n_bool + n_128)) {
        /* "static x;", "f() { }": C99 removed implicit int */
        if (!(opt_permissive & PERM_IMPLICIT_INT))
            error_at(loc, "type specifier missing, defaults to 'int'; ISO C99 and later do not support implicit int");
        warn_at(loc, "type specifier missing, defaults to 'int' (implicit int)");
    }
    if (!ty) {
        if (n_void + n_char + n_short + n_float + n_double + n_bool > 1 || n_long > 2 || n_int > 1 ||
            (n_int && (n_void || n_char || n_float || n_double || n_bool)) || (n_128 && (n_void + n_char + n_short + n_long + n_float + n_double + n_bool)) ||
            (n_signed && n_unsigned) || ((n_void || n_float || n_double || n_bool) && (n_signed || n_unsigned)) ||
            ((n_void || n_float || n_char || n_bool) && (n_long || n_short)) || (n_short && n_long) ||
            (n_double && (n_short || n_long > 1)))
            error_at(loc, "invalid combination of type specifiers");
        if (n_void)
            ty = ty_void;
        else if (n_128)
            ty = n_unsigned ? ty_uint128 : ty_int128;
        else if (n_bool)
            ty = ty_bool;
        else if (n_long > 1)
            ty = n_unsigned ? ty_ullong : ty_llong;
        else if (n_char)
            ty = n_unsigned ? ty_uchar : n_signed ? ty_schar : ty_char;
        else if (n_short)
            ty = n_unsigned ? ty_ushort : ty_short;
        else if (n_float)
            ty = ty_float;
        else if (n_double)
            ty = n_long ? ty_ldouble : ty_double;
        else if (n_long)
            ty = n_unsigned ? ty_ulong : ty_long;
        else
            ty = n_unsigned ? ty_uint : ty_int; /* includes the implicit int */
    }
    if (is_complex) {
        if (!type_is_float(ty) || ty->kind <= TY_FLOAT16)
            error_at(loc, "invalid complex type");
        ty = type_vector(ty, 2, 2);
    }
    /* (6.7.6: alignas does not make an object less strictly aligned than its type) */
    if (!opt_cxx && alignas_min && at.align < type_align(ty) && ty->kind != TY_VOID && type_complete(ty))
        error_at(loc, "_Alignas(%u) is less strict than the alignment of the type (%u)", at.align, type_align(ty));
    if (at.mode || at.align || at.vecsize)
        ty = attr_type(ty, &at);
    if (at.flags & AT_MAY_ALIAS)
        ty = type_pun(ty);
    /* C (6.7.4.1): restrict qualifies a pointer; (6.7.3.5) _Atomic is not of an array or a function */
    if (restr && !opt_cxx && ty->kind != TY_PTR)
        error_at(loc, "restrict qualifies a type that is not a pointer");
    if (!opt_cxx && (ty->quals & Q_ATOMIC) && (ty->kind == TY_ARRAY || ty->kind == TY_FUNC))
        error_at(loc, "_Atomic of an array or function type");
    ds_attr = at;
    ds_noret = noret;
    ds_inline = is_inline;
    ds_tls = tls;
    ds_constexpr = is_cx;
    return quals ? type_qual(ty, quals) : ty;
}

/* Declarator pieces, in the order they apply to the base type. */
enum { D_PTR, D_ARRAY, D_FUNC, D_REF };

typedef struct DOp {
    u8 kind;
    u8 quals, restr;
    u8 complete, variadic, oldstyle;
    u64 len;
    Type **params;
    u32 *pnames;
    u32 nparams;
    u32 vla; /* the length of an array, when it is not a constant */
    struct DOp *next;
} DOp;

static u32 vla_len; /* set by declarator: the outermost array's length, if not constant */

static int explicit_inst, spec_fn, has_decl_targs;
static TArgs decl_targs;
static Sym *decl_member; /* the declarator named this member of a class */

static int decl_qualified(void)
{
    Sym *s = lookup(tok.v);
    int k = peek()->kind;
    if (s && s->kind == SK_TEMPLATE && s->is_ctmpl)
        return k == T_LT;
    if (k != T_SCOPE)
        return 0;
    return s ? s->kind == SK_TYPEDEF : find_tag(tok.v) != 0;
}
static Token **last_pdef; /* C++: the default arguments of the last parameter list that had any */
static u32 *last_npdef;

static void param_list(DOp *op)
{
    Type *ptypes[1024]; /* (the standard asks for 127 parameters; generated code has more) */
    u32 pnames[1024], plocs[1024], n = 0;
    Token **pd = 0;
    u32 *npd = 0;

    op->kind = D_FUNC;
    if (!in_params)
        decl_ptoks = 0;
    if (tok.kind == T_RPAREN) {
        op->oldstyle = (u8)(!opt_cxx && !opt_c23); /* (C23: f() is f(void)) */
    } else if (tok.kind == KW(KW_VOID) && peek()->kind == T_RPAREN) {
        next();
    } else if (tok.kind == T_IDENT && !is_typename(&tok)) {
        op->oldstyle = 1; /* K&R identifier list */
        for (;;) {
            if (tok.kind != T_IDENT)
                error_at(tok.loc, "expected parameter name");
            if (n >= 127)
                error_at(tok.loc, "too many parameters");
            ptypes[n] = ty_int;
            plocs[n] = tok.loc;
            pnames[n++] = tok.v;
            next();
            if (!accept(T_COMMA))
                break;
        }
    } else {
        Token *lt = 0;
        u32 nlt = 0;
        int outer_found = pvla_found;
        if (!opt_cxx) {
            /* (kept while it is read, for a second reading should a size in it need one) */
            nlt = skim_to(T_RPAREN, &lt);
            replay(lt, nlt);
            pvla_found = 0;
            in_params++;
        }
        for (;;) {
            Type *t;
            u32 name = 0;
            int storage;
            if (accept(T_ELLIPSIS)) {
                op->variadic = 1;
                break;
            }
            if (n >= 1023)
                error_at(tok.loc, "too many parameters");
            plocs[n] = tok.loc;
            t = declspec(&storage);
            if (!opt_cxx && storage && storage != KW(KW_REGISTER))
                error_at(plocs[n], "a parameter has a storage class other than register"); /* (6.7.7.4) */
            t = declarator(t, &name);
            {
                Attr pa;
                memset(&pa, 0, sizeof pa);
                decl_suffix(&pa);
                if (pa.flags & AT_MSTATIC) {
                    if (n)
                        error_at(tok.loc, "[[mcc::static]] is for the first parameter of a function");
                    param_mstatic = 1;
                }
            }
            if (t->kind == TY_ARRAY)
                t = type_ptr(t->base);
            else if (t->kind == TY_FUNC)
                t = type_ptr(t);
            else if (t->kind == TY_VOID)
                error_at(tok.loc, "parameter has type void");
            if (opt_cxx && accept(T_ASSIGN)) {
                /* a default argument: kept as its tokens */
                if (!pd) {
                    pd = (Token **)arena_alloc(&A, 128 * sizeof(Token *));
                    npd = (u32 *)arena_alloc(&A, 128 * sizeof(u32));
                }
                npd[n] = skim(&pd[n]);
                pd[n] = with_semi(pd[n], npd[n]);
            }
            ptypes[n] = t;
            pnames[n++] = name;
            if (!accept(T_COMMA))
                break;
        }
        if (!opt_cxx) {
            in_params--;
            if (pvla_found && !in_params) {
                decl_ptoks = (Token *)arena_alloc(&A, (nlt ? nlt : 1) * sizeof(Token));
                memcpy(decl_ptoks, lt, nlt * sizeof(Token));
                decl_nptoks = nlt;
            }
            pvla_found |= outer_found;
            free(lt);
        }
    }
    expect(T_RPAREN);
    while (opt_cxx && tok.kind == T_IDENT && (tok.v == id_noexcept || tok.v == id_throw) && !lookup(tok.v)) {
        /* noexcept, noexcept(condition), throw(): nothing is thrown here either way */
        next();
        if (tok.kind == T_LPAREN) {
            int depth = 0;
            do {
                if (tok.kind == T_EOF)
                    error_at(tok.loc, "expected ')'");
                depth += tok.kind == T_LPAREN ? 1 : tok.kind == T_RPAREN ? -1 : 0;
                next();
            } while (depth);
        }
    }
    if (pd) {
        last_pdef = pd;
        last_npdef = npd;
    }
    {
        /* two parameters of one name (C23 6.7p3) */
        u32 i, j;
        for (i = 1; i < n; i++)
            for (j = 0; pnames[i] && j < i; j++)
                if (pnames[j] == pnames[i])
                    error_note(plocs[i], plocs[j], "the first declaration of it is here",
                               "redefinition of parameter '%s'", intern_str(pnames[i]));
    }
    op->nparams = n;
    if (n) {
        op->params = (Type **)arena_alloc(&A, n * sizeof(Type *));
        op->pnames = (u32 *)arena_alloc(&A, n * sizeof(u32));
        memcpy(op->params, ptypes, n * sizeof(Type *));
        memcpy(op->pnames, pnames, n * sizeof(u32));
    }
}

/* An array's length. In a function body it need not be constant: *vla is then the
   value, and the array is one whose size is found when the declaration is reached. */
static i64 array_len(u32 *vla)
{
    Expr e;
    u64 v = 0;
    u32 loc = tok.loc;
    if (!F->cur || !level)
        return const_int_expr();
    cond_expr(&e);
    rvalue(&e);
    if (!type_is_int(e.ty))
        error_at(loc, "integer constant expression required");
    if (ir_is_const(F, e.v, &v))
        return (i64)v;
    if (ub_on(SAN_VLA)) {
        Expr l = e;
        convert(&l, type_is_unsigned(e.ty) ? ty_ulong : ty_long);
        ub_check(SAN_VLA, ir_ins(F, type_is_unsigned(e.ty) ? OP_EQ : OP_SLE, IT_I32, l.v, ir_const(F, IT_I64, 0)), 'V',
                 type_is_unsigned(e.ty) ? 'm' : 'l', e.ty, 0, l.v, 0, loc);
    }
    convert(&e, ty_ulong);
    *vla = e.v;
    return 0;
}

static DOp *declarator_ops(u32 *name)
{
    DOp *head = 0, **tail = &head, *suffix = 0, *inner = 0, *op;

    if (tok.kind == KW(KW_ATTRIBUTE) && !opt_cxx)
        attributes(&dcl_attr); /* "int (__attribute__((cdecl)) *)(void)": before the '*' too */
    while (tok.kind == T_STAR || (opt_cxx && (tok.kind == T_AMP || tok.kind == T_ANDAND))) {
        op = (DOp *)arena_alloc(&A, sizeof(DOp));
        op->kind = tok.kind == T_STAR ? D_PTR : D_REF;
        next();
        for (;;) {
            if (accept(KW(KW_CONST)))
                op->quals |= Q_CONST;
            else if (accept(KW(KW_VOLATILE)))
                op->quals |= Q_VOLATILE;
            else if (accept(KW(KW_ATOMIC)))
                op->quals |= Q_ATOMIC;
            else if (accept(KW(KW_RESTRICT)))
                op->restr = 1;
            else if (tok.kind == KW(KW_ATTRIBUTE))
                attributes(&dcl_attr); /* "void *__section(x) p": they are the variable's */
            else
                break;
        }
        *tail = op;
        tail = &op->next;
    }
    if (tok.kind == KW(KW_ATTRIBUTE))
        attributes(&dcl_attr);
    if (tok.kind == T_LPAREN) {
        Token *p = peek();
        if (p->kind == T_STAR || p->kind == T_LPAREN || p->kind == T_LBRACK || p->kind == KW(KW_ATTRIBUTE) ||
            (opt_cxx && (p->kind == T_AMP || p->kind == T_ANDAND)) || (p->kind == T_IDENT && !is_typename(p))) {
            next();
            inner = declarator_ops(name);
            expect(T_RPAREN);
        }
    } else if (tok.kind == T_IDENT && opt_cxx && decl_qualified()) {
        /* Class::member or Class<args>::member, defined outside its class */
        cxx_named_type();
        if (!cxx_member)
            error_at(tok.loc, "expected the name of a member");
        decl_member = cxx_member;
        cxx_member = 0;
        *name = decl_member->name;
    } else if (tok.kind == T_IDENT) {
        *name = tok.v;
        next();
        if (opt_cxx && tok.kind == T_LT && (explicit_inst || spec_fn)) {
            parse_targs(&decl_targs);
            has_decl_targs = 1;
        }
    }
    for (;;) {
        if (accept(T_LBRACK)) {
            op = (DOp *)arena_alloc(&A, sizeof(DOp));
            op->kind = D_ARRAY;
            while (tok.kind == KW(KW_STATIC) || tok.kind == KW(KW_CONST) || tok.kind == KW(KW_VOLATILE) ||
                   tok.kind == KW(KW_RESTRICT))
                next(); /* C99, in parameters */
            if (tok.kind == T_STAR && peek()->kind == T_RBRACK) {
                /* C99 [*], in a prototype: a variable length array of a size not said. Taken as one element, so
                   that it can be the element of an array in turn; the definition's [n] goes with it */
                next();
                op->len = 1;
                op->complete = 1;
            } else if (tok.kind != T_RBRACK && in_params && !opt_cxx && param_size_deferred()) {
                pvla_found = 1; /* (an array of unknown size for now) */
            } else if (tok.kind != T_RBRACK) {
                i64 n = array_len(&op->vla);
                if (n < 0)
                    error_at(tok.loc, "array size is negative");
                op->len = (u64)n;
                op->complete = !op->vla;
            }
            expect(T_RBRACK);
        } else if (tok.kind == T_LPAREN) {
            if (opt_cxx && level > 0 && !inner && !suffix && F != const_func) {
                Token *pk = peek();
                if (!is_typename(pk) && pk->kind != T_RPAREN && pk->kind != T_ELLIPSIS)
                    break; /* C++: "type name(arguments)" gives the variable its value */
            }
            next();
            op = (DOp *)arena_alloc(&A, sizeof(DOp));
            param_list(op);
        } else {
            break;
        }
        op->next = suffix; /* suffixes apply right to left */
        suffix = op;
    }
    *tail = suffix;
    while (*tail)
        tail = &(*tail)->next;
    *tail = inner;
    return head;
}

static Type *declarator(Type *base, u32 *name)
{
    DOp *op = declarator_ops(name);
    vla_len = 0;
    for (; op; op = op->next) {
        vla_len = op->kind == D_ARRAY ? op->vla : 0;
        switch (op->kind) {
        case D_PTR:
            base = type_ptr(base);
            if (op->quals)
                base = type_qual(base, op->quals);
            if (op->restr && (opt_cuda || opt_alias_roots())) /* (x86-64 host: PARAM_RESTRICT) */
                base = type_restrict(base);
            break;
        case D_REF:
            if (base->kind != TY_REF)
                base = type_ref(base);
            break;
        case D_ARRAY:
            if (in_params && pvla_found && base->kind == TY_ARRAY && !base->complete && !base->vslot) {
                /* (of arrays whose size is put off: put off with them) */
                base = type_array(base, 0, 0);
                break;
            }
            if (base->kind == TY_FUNC || (!type_complete(base) && !(base->kind == TY_ARRAY && base->vslot)))
                error_at(tok.loc, "array of an incomplete or function type");
            if ((op->vla || (base->kind == TY_ARRAY && base->vslot && op->complete)) && F->cur && level > 0) {
                /* a length known only when the program runs: the type's size is kept in a slot */
                u32 esz = base->kind == TY_ARRAY && base->vslot
                              ? ir_load(F, IT_I64, M_64, ir_slot_addr(F, base->vslot - 1, 0))
                              : ir_const(F, IT_I64, type_size(base));
                u32 vs = ir_new_slot(F, 8, 8);
                ir_store(F, M_64, ir_slot_addr(F, vs, 0),
                         ir_ins(F, OP_MUL, IT_I64, op->vla ? op->vla : ir_const(F, IT_I64, op->len), esz));
                base = type_array(base, 0, 0);
                base->vslot = vs + 1;
            } else {
                base = type_array(base, op->len, op->complete);
            }
            break;
        default:
            if (base->kind == TY_FUNC || base->kind == TY_ARRAY)
                error_at(tok.loc, "function returning a function or an array");
            base = type_func(base, op->params, op->pnames, op->nparams, op->variadic, op->oldstyle);
            break;
        }
    }
    return base;
}

static Type *type_name(void)
{
    u32 name = 0;
    Type *t = declspec(0);
    t = declarator(t, &name);
    if (name)
        error_at(tok.loc, "unexpected identifier in type name");
    if (tok.kind == KW(KW_ATTRIBUTE)) {
        Attr a;
        memset(&a, 0, sizeof a);
        attributes(&a);
        t = attr_type(t, &a);
    }
    return t;
}

/* ---- initializers ---- */

typedef struct InitReloc {
    u64 off;
    u32 sym;
    i64 addend;
} InitReloc;

typedef struct Init {
    int is_static;
    Buf buf;         /* static: the object's bytes */
    InitReloc *rel;  /* static: addresses to relocate */
    u32 nrel, caprel;
    u32 slot;        /* automatic: the object's slot */
    u64 max;         /* highest offset written, for incomplete arrays */
    Expr pending;    /* an expression parsed ahead of its use */
    int has_pending;
    int try_static;  /* automatic, but the bytes are kept in buf too while every element is a constant */
    int nonconst;    /* try_static: one was not */
} Init;

static void init_reserve(Init *in, u64 end)
{
    if (end > in->max)
        in->max = end;
    if ((in->is_static || in->try_static) && end > in->buf.len)
        buf_zero(&in->buf, (size_t)(end - in->buf.len));
}

static void init_scalar(Init *in, Type *ty, u64 off, Field *bf)
{
    Expr e;
    u32 loc = tok.loc;
    int braced = 0;
    if (in->has_pending) {
        e = in->pending;
        in->has_pending = 0;
    } else {
        braced = accept(T_LBRACE);
        assign_expr(&e);
        rvalue(&e);
        if (braced) {
            accept(T_COMMA);
            expect(T_RBRACE);
        }
    }
    qual_keep(&e, ty, loc, "initializer");
    int_ptr(&e, ty, loc, "initializer");
    ptr_conv(&e, ty, loc, "initializer");
    narrow_conv(&e, ty, loc, "initializer");
    if (special_pair(ty, e.ty))
        convert(&e, ty);
    if (type_is_record(ty) != type_is_record(e.ty))
        error_at(loc, "incompatible initializer");
    init_reserve(in, off + type_size(ty));
    if (in->is_static && type_is_record(ty)) {
        /* a constant structure: the bytes of a compound literal */
        Ins *i = &F->ins[e.v];
        ObjSym *os = i->op == OP_ADDR ? &O->syms[i->a] : 0;
        u64 size = type_size(ty), src;
        u32 k, sec;
        if (!os || (os->sec != SEC_DATA && os->sec != SEC_CONST) || os->name)
            error_at(loc, "initializer is not a constant");
        sec = os->sec;
        src = os->value + (u64)(i64)(i32)i->b;
        memcpy(in->buf.p + off, O->sec[sec].p + src, (size_t)size);
        for (k = 0; k < O->nrel[sec]; k++) {
            ObjReloc *r = &O->rel[sec][k];
            if (r->off < src || r->off >= src + size)
                continue;
            if (in->nrel == in->caprel) {
                in->caprel = in->caprel ? in->caprel * 2 : 16;
                in->rel = (InitReloc *)xrealloc(in->rel, in->caprel * sizeof(InitReloc));
            }
            in->rel[in->nrel].off = off + (r->off - src);
            in->rel[in->nrel].sym = r->sym;
            in->rel[in->nrel].addend = r->addend;
            in->nrel++;
        }
        return;
    }
    if (!in->is_static) {
        Expr lv;
        if (!type_is_record(ty))
            convert(&e, ty);
        if (in->try_static && !in->nonconst) {
            Ins *ci = &F->ins[e.v];
            u32 size = (u32)type_size(ty), k;
            u64 v = (u64)ci->a | ((u64)ci->b << 32);
            if (bf || type_is_record(ty) || type_is_128(ty) || (ci->op != OP_CONST && ci->op != OP_FCONST))
                in->nonconst = 1;
            else
                for (k = 0; k < size; k++)
                    in->buf.p[off + k] = (u8)(v >> (8 * k));
        }
        set_expr(&lv, ty, ir_slot_addr(F, in->slot, (i64)off), 1);
        if (bf) {
            lv.bitoff = bf->bitoff;
            lv.bitwidth = bf->bitwidth;
        }
        store_expr(&lv, &e);
        return;
    }
    if (cx_init_name)
        cx_exact(&e, ty, loc);
    convert(&e, ty);
    {
        Ins *i = &F->ins[e.v];
        u64 v = (u64)i->a | ((u64)i->b << 32);
        u8 *p = in->buf.p + off;
        u32 size = (u32)type_size(ty), k;
        for (k = 0; k < in->nrel; k++) /* a later initializer replaces an earlier one */
            if (in->rel[k].off + 8 > off && in->rel[k].off < off + size)
                in->rel[k--] = in->rel[--in->nrel];
        if (type_is_128(ty)) {
            u64 h;
            if (!ir_is_const(F, e.v, &v) || !ir_is_const(F, e.hi, &h))
                error_at(loc, "initializer is not a constant");
            for (k = 0; k < 8; k++) {
                p[k] = (u8)(v >> (8 * k));
                p[8 + k] = (u8)(h >> (8 * k));
            }
            return;
        }
        if (i->op == OP_ADDR) {
            if (size != 8 || bf)
                error_at(loc, "initializer is not a constant");
            if (in->nrel == in->caprel) {
                in->caprel = in->caprel ? in->caprel * 2 : 16;
                in->rel = (InitReloc *)xrealloc(in->rel, in->caprel * sizeof(InitReloc));
            }
            in->rel[in->nrel].off = off;
            in->rel[in->nrel].sym = i->a;
            in->rel[in->nrel].addend = (i32)i->b;
            in->nrel++;
            return;
        }
        if (i->op != OP_CONST && i->op != OP_FCONST)
            error_at(loc, "initializer is not a constant");
        if (bf) {
            u64 mask = (bf->bitwidth >= 64 ? ~(u64)0 : (((u64)1 << bf->bitwidth) - 1)) << bf->bitoff;
            u64 old = 0;
            for (k = 0; k < size; k++)
                old |= (u64)p[k] << (8 * k);
            v = (old & ~mask) | ((v << bf->bitoff) & mask);
        }
        for (k = 0; k < size; k++)
            p[k] = (u8)(v >> (8 * k));
    }
}

static int is_char_array(Type *t)
{
    return t->kind == TY_ARRAY && (t->base->kind == TY_CHAR || t->base->kind == TY_SCHAR || t->base->kind == TY_UCHAR);
}

/* 1: t is an array that the string literal token s can be the value of: of characters, or for L"..." (wchar_t),
   u"..." and U"..." of integers of the units' width */
static int str_array(Type *t, const Token *s)
{
    u32 w;
    if (s->kind != T_STR || t->kind != TY_ARRAY)
        return 0;
    w = str_unit(s);
    return w == 1 ? is_char_array(t) : type_is_int(t->base) && t->base->kind != TY_BOOL && type_size(t->base) == w;
}

static void init_string(Init *in, Type *ty, u64 off)
{
    Buf b;
    u64 n, w = type_size(ty->base);
    memset(&b, 0, sizeof b);
    string_literal(&b);
    n = b.len;
    if (ty->complete) {
        if (n - w > ty->len * w) /* (not allowed, but gcc and clang take it with this warning, and programs rely on that) */
            warn_at(tok.loc, "string is too long for the array: the excess is dropped");
        if (n > ty->len * w)
            n = ty->len * w; /* the terminator may be dropped */
    }
    init_reserve(in, off + n);
    in->nonconst = 1;
    if (in->is_static)
        memcpy(in->buf.p + off, b.p, (size_t)n);
    else
        emit_mem(OP_MEMCPY, ir_slot_addr(F, in->slot, (i64)off), ir_addr(F, string_sym(b.p, b.len), 0), n, 1);
    buf_free(&b);
}

static void init_list(Init *in, Type *ty, u64 off, int braced, int desig);

/* 1: the first scalar that an initializer without braces for t would set is in an array of characters, so a string
   there is that array's value ("struct U lu = { 3, 5, 6, 7, 8, 4, "huhu", 43 };") and not an expression */
static int leads_with_chars(Type *t)
{
    for (;;) {
        if (is_char_array(t))
            return 1;
        if (t->kind == TY_ARRAY) {
            t = t->base;
        } else if (type_is_record(t) && VK(t) == 0) {
            Field *f = t->canon->fields;
            while (f && !f->name && !type_is_record(f->ty))
                f = f->next;
            if (!f)
                return 0;
            t = f->ty;
        } else {
            return 0;
        }
    }
}

/* An array or a record that gets an initializer of its own, a list in braces or a string, where something was
   initialised before ("{ { "foo", 1 }, [0].I = { "a" } }"): the new one replaces all of it, what it does not name
   is zero again. */
static void init_clear(Init *in, Type *ty, u64 off)
{
    u64 size, end;
    u32 k;
    if (off >= in->max || (ty->kind == TY_ARRAY && !ty->complete))
        return;
    size = type_size(ty);
    if (!size)
        return;
    if (in->is_static || in->try_static) {
        end = off + size < in->buf.len ? off + size : in->buf.len;
        if (end > off)
            memset(in->buf.p + off, 0, (size_t)(end - off));
        for (k = 0; k < in->nrel; k++)
            if (in->rel[k].off >= off && in->rel[k].off < off + size)
                in->rel[k--] = in->rel[--in->nrel];
    }
    if (!in->is_static)
        emit_mem(OP_MEMZERO, ir_slot_addr(F, in->slot, (i64)off), 0, size, 1);
}

/* is the token the name of a constexpr function? Its call may be the whole value of a constant structure */
static int cx_fn_name(const Token *t)
{
    Sym *s;
    if (t->kind != T_IDENT)
        return 0;
    s = lookup(t->v);
    return s && s->is_cx && s->ty && s->ty->kind == TY_FUNC;
}

static void init_elem(Init *in, Type *ty, u64 off, Field *bf)
{
    if ((ty->kind != TY_ARRAY && !type_is_record(ty)) || (VK(ty) == 2 && (in->has_pending || tok.kind != T_LBRACE))) {
        init_scalar(in, ty, off, bf); /* a complex number is a scalar */
        return;
    }
    if (!in->has_pending) {
        if (str_array(ty, &tok)) {
            init_clear(in, ty, off);
            init_string(in, ty, off);
            return;
        }
        if (tok.kind == T_LBRACE && str_array(ty, peek())) {
            next();
            init_clear(in, ty, off);
            init_string(in, ty, off);
            accept(T_COMMA);
            expect(T_RBRACE);
            return;
        }
        if (accept(T_LBRACE)) {
            init_clear(in, ty, off);
            init_list(in, ty, off, 1, 0);
            return;
        }
        if (type_is_record(ty) && (!in->is_static || tok.kind == T_LPAREN || cx_fn_name(&tok)) && !(tok.kind == T_STR && leads_with_chars(ty))) {
            /* either a whole structure value or its first member */
            assign_expr(&in->pending);
            rvalue(&in->pending);
            in->has_pending = 1;
        }
    }
    if (in->has_pending && type_is_record(ty) && type_is_record(in->pending.ty) &&
        in->pending.ty->canon == ty->canon) {
        init_scalar(in, ty, off, 0);
        return;
    }
    init_list(in, ty, off, 0, 0);
}

/* The rest of a designator after its first step: ".member" and "[index]"
   lead further into the object at *off of type *ty. */
static Field *designator_rest(Type **ty, u64 *off)
{
    Field *bf = 0;
    for (;;) {
        Type *t = *ty;
        if (accept(T_DOT)) {
            u64 o = 0;
            Field *f;
            if (tok.kind != T_IDENT || !type_is_record(t))
                error_at(tok.loc, "invalid designator");
            f = type_member(t, tok.v, &o);
            if (!f)
                error_at(tok.loc, "no member named '%s'", intern_str(tok.v));
            next();
            *off += o;
            *ty = f->ty;
            bf = f->bitwidth ? f : 0;
        } else if (accept(T_LBRACK)) {
            i64 i = const_int_expr();
            expect(T_RBRACK);
            if (t->kind != TY_ARRAY || i < 0)
                error_at(tok.loc, "invalid designator");
            *off += (u64)i * type_size(t->base);
            *ty = t->base;
            bf = 0;
        } else {
            return bf;
        }
    }
}

/* the comma after an element of a list: taken, unless the list has no braces of its own and what follows the comma
   is for an enclosing list (its end, or a designator) */
static int list_comma(int braced)
{
    if (tok.kind != T_COMMA)
        return 0;
    if (!braced) {
        int k = peek()->kind;
        if (k == T_RBRACE || k == T_DOT || k == T_LBRACK)
            return 0;
    }
    next();
    return 1;
}

/* desig: the list has no braces and starts with the rest of a designator, ".member" or "[index]" at the token: the
   element that names is initialised first and the ones after it follow, as the language has it for what comes after a
   designator ("{ .a[1] = 5, 6, 7 }": a[1], a[2] and the member after a). */
static void init_list(Init *in, Type *ty, u64 off, int braced, int desig)
{
    if (ty->kind == TY_ARRAY) {
        u64 i = 0, esize = type_size(ty->base), top = 0;
        for (;;) {
            if (tok.kind == T_RBRACE && !in->has_pending)
                break;
            if (!braced && !desig && !in->has_pending && (tok.kind == T_DOT || tok.kind == T_LBRACK))
                break; /* a designator for an enclosing object */
            if ((braced || desig) && tok.kind == T_LBRACK) {
                /* [index] = value, [first ... last] = value */
                i64 lo, hi;
                Type *t = ty->base;
                u64 o;
                Field *bf;
                next();
                lo = hi = const_int_expr();
                if (accept(T_ELLIPSIS))
                    hi = const_int_expr();
                expect(T_RBRACK);
                if (lo < 0 || hi < lo || (ty->complete && (u64)hi >= ty->len))
                    error_at(tok.loc, "array index in initializer is out of range");
                o = off + (u64)lo * esize;
                desig = 0;
                if (hi > lo) {
                    Token *toks;
                    u32 n;
                    i64 k;
                    bf = designator_rest(&t, &o);
                    accept(T_ASSIGN);
                    n = skim(&toks);
                    for (k = lo; k <= hi; k++) {
                        /* the value is evaluated once ("[0 ... 1] = ++c" adds one to c): in a function, when it
                           is not all constants, the elements after the first are copies of the first */
                        if (k > lo && !in->is_static && !bf && (!in->try_static || in->nonconst)) {
                            emit_mem(OP_MEMCPY, ir_slot_addr(F, in->slot, (i64)(o + (u64)(k - lo) * esize)),
                                     ir_slot_addr(F, in->slot, (i64)o), type_size(t), 1);
                            continue;
                        }
                        replay(toks, n);
                        init_elem(in, t, o + (u64)(k - lo) * esize, bf);
                    }
                } else if ((tok.kind == T_DOT || tok.kind == T_LBRACK) && (t->kind == TY_ARRAY || type_is_record(t)) && VK(t) != 2) {
                    init_list(in, t, o, 0, 1);
                } else {
                    bf = designator_rest(&t, &o);
                    accept(T_ASSIGN);
                    init_elem(in, t, o, bf);
                }
                i = (u64)hi + 1;
                if (i > top)
                    top = i;
            } else {
                if (desig)
                    error_at(tok.loc, "invalid designator");
                if (ty->complete && i >= ty->len) {
                    if (braced)
                        error_at(tok.loc, "too many initializers");
                    break;
                }
                init_elem(in, ty->base, off + i * esize, 0);
                i++;
                if (i > top)
                    top = i;
            }
            if (!braced && ty->complete && i >= ty->len)
                break;
            if (!list_comma(braced))
                break;
        }
        if (!ty->complete)
            init_reserve(in, off + top * esize);
    } else {
        Field *f = ty->canon->fields;
        if (!type_complete(ty))
            error_at(tok.loc, "initializer for an incomplete type");
        for (;;) {
            while (f && !f->name && !type_is_record(f->ty))
                f = f->next; /* unnamed bit-fields are padding */
            if (tok.kind == T_RBRACE && !in->has_pending)
                break;
            if (!braced && !desig && !in->has_pending && (tok.kind == T_DOT || tok.kind == T_LBRACK))
                break;
            if ((braced || desig) && !in->has_pending &&
                (tok.kind == T_DOT || (tok.kind == T_IDENT && peek()->kind == T_COLON))) {
                /* .member = value (or the old "member: value") */
                int old = tok.kind == T_IDENT;
                Type *t;
                u64 o = 0;
                Field *g, *bf, *top;
                if (!old)
                    next();
                if (tok.kind != T_IDENT)
                    error_at(tok.loc, "expected a member name");
                g = type_member(ty, tok.v, &o);
                if (!g)
                    error_at(tok.loc, "no member named '%s'", intern_str(tok.v));
                /* the member of this structure it is, or is inside of */
                for (top = ty->canon->fields; top; top = top->next) {
                    u64 dummy = 0;
                    if (top == g || (!top->name && type_is_record(top->ty) && type_member(top->ty, tok.v, &dummy)))
                        break;
                }
                next();
                t = g->ty;
                o += off;
                bf = g->bitwidth ? g : 0;
                desig = 0;
                if (old) {
                    expect(T_COLON);
                    init_elem(in, t, o, bf);
                } else if ((tok.kind == T_DOT || tok.kind == T_LBRACK) && (t->kind == TY_ARRAY || type_is_record(t)) && VK(t) != 2) {
                    init_list(in, t, o, 0, 1);
                } else {
                    Field *b2 = designator_rest(&t, &o);
                    if (t != g->ty || b2)
                        bf = b2;
                    accept(T_ASSIGN);
                    init_elem(in, t, o, bf);
                }
                f = ty->kind == TY_UNION || !top ? 0 : top->next;
            } else {
                if (desig)
                    error_at(tok.loc, "invalid designator");
                if (!f) {
                    if (braced)
                        error_at(tok.loc, "too many initializers");
                    break;
                }
                init_elem(in, f->ty, off + f->off, f->bitwidth ? f : 0);
                f = ty->kind == TY_UNION ? 0 : f->next;
            }
            while (f && !f->name && !type_is_record(f->ty))
                f = f->next;
            if (!braced && !f)
                break;
            if (!list_comma(braced))
                break;
        }
    }
    if (braced)
        expect(T_RBRACE);
}

/* Parses "= initializer" for an object of type *typ (completing arrays). */
static void initializer(Init *in, Type **typ)
{
    Type *ty = *typ;
    in->max = 0;
    in->has_pending = 0;
    if (ty->kind == TY_ARRAY || type_is_record(ty)) {
        if (str_array(ty, &tok) || (tok.kind == T_LBRACE && str_array(ty, peek())))
            init_elem(in, ty, 0, 0);
        else if (tok.kind == T_LPAREN && str_array(ty, peek())) {
            /* GNU: the string may stand in parentheses */
            next();
            init_elem(in, ty, 0, 0);
            expect(T_RPAREN);
        } else if (accept(T_LBRACE))
            init_list(in, ty, 0, 1, 0);
        else if (type_is_record(ty))
            init_elem(in, ty, 0, 0);
        else
            error_at(tok.loc, "invalid initializer");
        if (ty->kind == TY_ARRAY && !ty->complete) {
            u64 esize = type_size(ty->base);
            *typ = type_array(ty->base, esize ? (in->max + esize - 1) / esize : 0, 1);
            (*typ)->quals = ty->quals;
        }
    } else {
        init_scalar(in, ty, 0, 0);
    }
}

/* ---- objects ---- */

/* Data with internal linkage that holds addresses is kept back until
   something refers to it: tables of functions that only dead code uses
   would otherwise keep those functions, and whatever they call, alive. */
typedef struct HeldData {
    u32 sym, nrel, align;
    int sec;
    u64 size;
    char *bytes;
    InitReloc *rel;
} HeldData;

static HeldData *held;
static u32 nheld, capheld;
static u32 *held_of; /* object symbol -> 1 + its place in held, 0 once emitted */
static u32 nheld_of;

static int held_emit(u32 sym)
{
    HeldData *h;
    u64 off;
    u32 k;
    if (sym >= nheld_of || !held_of[sym])
        return 0;
    h = &held[held_of[sym] - 1];
    held_of[sym] = 0;
    off = obj_reserve(O, h->sec, h->size, h->align);
    buf_put(&O->sec[h->sec], h->bytes, (size_t)h->size);
    for (k = 0; k < h->nrel; k++)
        obj_add_reloc(O, h->sec, (u32)(off + h->rel[k].off), R_ABS64, h->rel[k].sym, h->rel[k].addend);
    O->syms[sym].sec = (u16)h->sec;
    O->syms[sym].value = off;
    O->syms[sym].kind = 2;
    O->syms[sym].size = h->size;
    free(h->bytes);
    free(h->rel);
    return 1;
}

static void define_data(Sym *s, Init *in)
{
    u32 sym = sym_obj(s), k, section = s->section;
    u64 size = type_size(s->ty), off;
    Type *t = s->ty;
    int sec;
    sym_align(sym, s->ty); /* the type may have been completed since the symbol was made */
    if (s->is_tls) /* what every thread gets a copy of */
        section = intern_cstr(in ? ".tdata" : ".tbss");
    while (t->kind == TY_ARRAY)
        t = t->base;
    if (in && in->nrel && s->is_static && !section && !(s->aflags & AT_USED) && O->syms[sym].name &&
        opt_target == TARGET_LINUX) {
        HeldData *h;
        if (nheld == capheld) {
            capheld = capheld ? capheld * 2 : 64;
            held = (HeldData *)xrealloc(held, capheld * sizeof(HeldData));
        }
        if (sym >= nheld_of) {
            u32 n = sym + 256;
            held_of = (u32 *)xrealloc(held_of, n * sizeof(u32));
            memset(held_of + nheld_of, 0, (n - nheld_of) * sizeof(u32));
            nheld_of = n;
        }
        h = &held[nheld++];
        held_of[sym] = nheld;
        if (in->buf.len < size)
            buf_zero(&in->buf, (size_t)(size - in->buf.len));
        if (in->buf.len > size && type_is_record(s->ty))
            size = in->buf.len;
        h->sym = sym;
        h->sec = t->quals & Q_CONST ? SEC_CONST : SEC_DATA;
        h->size = size;
        h->align = type_align(s->ty) < 8 && size >= 8 ? 8 : (u32)type_align(s->ty);
        h->bytes = (char *)xmalloc((size_t)size + 1);
        memcpy(h->bytes, in->buf.p, (size_t)size);
        h->nrel = in->nrel;
        h->rel = (InitReloc *)xmalloc(in->nrel * sizeof(InitReloc));
        memcpy(h->rel, in->rel, in->nrel * sizeof(InitReloc));
        s->defined = 1;
        return;
    }
    if (section) {
        /* a section the program names: often an array put together by the
           linker, so nothing but the type decides the alignment */
        {
            /* ".bss..page_aligned" and its like hold no bytes in the file, as in GCC */
            const char *sn = intern_str(section);
            int bss = (strncmp(sn, ".bss", 4) == 0 && (!sn[4] || sn[4] == '.')) || (s->is_tls && !in);
            sec = obj_section(O, section, s->is_tls ? SF_ALLOC | SF_WRITE | SF_TLS | (bss ? SF_NOBITS : 0)
                                          : bss ? SF_ALLOC | SF_WRITE | SF_NOBITS
                                                : SF_ALLOC | (t->quals & Q_CONST ? 0 : SF_WRITE));
        }
        if (in && in->buf.len > size && type_is_record(s->ty))
            size = in->buf.len;
        off = obj_reserve(O, sec, size, type_align(s->ty));
        if (!(O->secflags[sec] & SF_NOBITS)) {
            size_t n = !in ? 0 : in->buf.len < size ? in->buf.len : (size_t)size;
            if (n)
                buf_put(&O->sec[sec], in->buf.p, n);
            buf_zero(&O->sec[sec], (size_t)size - n);
        }
        for (k = 0; in && k < in->nrel; k++)
            obj_add_reloc(O, sec, (u32)(off + in->rel[k].off), R_ABS64, in->rel[k].sym, in->rel[k].addend);
    } else if (!in) {
        off = obj_reserve(O, SEC_BSS, size, type_align(s->ty) < 8 && size >= 8 ? 8 : type_align(s->ty));
        O->sec[SEC_BSS].len = (size_t)(off + size);
        sec = SEC_BSS;
    } else {
        /* Mach-O keeps addresses out of its constant section; ELF does not mind */
        sec = (t->quals & Q_CONST) && (in->nrel == 0 || opt_target == TARGET_LINUX) ? SEC_CONST : SEC_DATA;
        if (in->buf.len < size)
            buf_zero(&in->buf, (size_t)(size - in->buf.len));
        if (in->buf.len > size && type_is_record(s->ty))
            size = in->buf.len; /* a flexible array member was given elements */
        off = obj_reserve(O, sec, size, type_align(s->ty) < 8 && size >= 8 ? 8 : type_align(s->ty));
        buf_put(&O->sec[sec], in->buf.p, (size_t)size);
        for (k = 0; k < in->nrel; k++)
            obj_add_reloc(O, sec, (u32)(off + in->rel[k].off), R_ABS64, in->rel[k].sym, in->rel[k].addend);
    }
    O->syms[sym].sec = (u16)sec;
    O->syms[sym].value = off;
    O->syms[sym].kind = (u8)(s->is_tls ? 3 : 2);
    O->syms[sym].size = size;
    s->defined = 1;
}

/* An automatic array of constant numbers ("const int t[13][3] = {...}" in a function): its initializer, all constant,
   makes it an object of the program's (each call built its own copy on the stack: ufsm's tol_dir table, 1248 bytes of
   local memory in loss_stats_k). Its address may differ between two calls at once only for a recursive function that
   compares them, which no table does. MCC_NOCTAB: off. */
static int opt_no_const_tables = -1;

static int const_table(Type *ty)
{
    Type *e = ty;
    if (opt_no_const_tables < 0)
        opt_no_const_tables = getenv("MCC_NOCTAB") != 0;
    if (ty->kind != TY_ARRAY || !type_complete(ty))
        return 0;
    while (e->kind == TY_ARRAY)
        e = e->base;
    return (e->quals & Q_CONST) && !(e->quals & Q_VOLATILE) && (type_is_int(e) || type_is_float(e));
}

static void static_init(Sym *s)
{
    Init in;
    Func *saved = F;
    memset(&in, 0, sizeof in);
    in.is_static = 1;
    F = const_func;
    initializer(&in, &s->ty);
    F = saved;
    if (!type_complete(s->ty))
        error_at(tok.loc, "variable has an incomplete type");
    define_data(s, &in);
    buf_free(&in.buf);
    free(in.rel);
}

static void static_init_sym(Sym *s)
{
    static_init(s);
}

/* An unnamed automatic object of type t set from the initializer that
   follows; *e becomes that object. */
static void initializer_for(Expr *e, Type *t)
{
    Init in;
    u32 zero = 0, slot = ir_new_slot(F, type_complete(t) ? type_size(t) : 0, type_align(t));
    memset(&in, 0, sizeof in);
    in.slot = slot;
    if (t->kind == TY_ARRAY || type_is_record(t))
        zero = emit_mem(OP_MEMZERO, ir_slot_addr(F, slot, 0), 0, type_size(t), type_align(t));
    initializer(&in, &t);
    F->slots[slot].size = (u32)type_size(t);
    if (zero)
        F->ins[zero].c = (u32)type_size(t);
    set_expr(e, t, ir_slot_addr(F, slot, 0), 1);
}

/* Declares a global (file scope, or block scope extern/function). */
/* C++: whether two function types take the same parameters. */
static int same_params(Type *a, Type *b)
{
    u32 k;
    if (a->nparams != b->nparams || a->variadic != b->variadic)
        return 0;
    for (k = 0; k < a->nparams; k++)
        if (!type_compatible(unqual(a->params[k]), unqual(b->params[k])))
            return 0;
    return 1;
}

static Sym *declare_global(u32 name, Type *ty, int storage, u32 loc)
{
    Sym *s;
    names_reserve(name);
    if (opt_cxx && ty->kind == TY_FUNC) {
        /* functions of one name are told apart by their parameters */
        Sym *last = 0;
        for (s = gsyms[name]; s; last = s, s = s->over) {
            if (s->kind != SK_VAR)
                continue;
            if (s->ty->kind != TY_FUNC)
                error_at(loc, "'%s' redeclared as a different kind of symbol", intern_str(name));
            if (same_params(s->ty, ty)) {
                s->ty = ty;
                return s;
            }
        }
        s = new_sym(name, SK_VAR, ty);
        s->is_static = storage == KW(KW_STATIC) || anon_ns > 0;
        s->c_link = extern_c > 0 || name == id_main || pp_in_system(loc);
        if (!s->c_link)
            s->asmname = mg_func(name, 0, 0, ty);
        if (last)
            last->over = s;
        else
            gsyms[name] = s;
        return s;
    }
    s = gsyms[name];
    if (s) {
        if (!type_compatible(s->ty, ty))
            error_at(loc, "conflicting types for '%s'", intern_str(name));
        /* internal linkage after external (C23 6.2.2p7: undefined; gcc and clang refuse it) */
        if (storage == KW(KW_STATIC) && !s->is_static && s->ext_said)
            error_note(loc, s->loc, "the earlier declaration is here", "static declaration of '%s' follows a non-static declaration",
                       intern_str(name));
        /* keep the most informative type */
        if ((ty->kind == TY_FUNC && s->ty->oldstyle && !ty->oldstyle) ||
            (ty->kind == TY_ARRAY && !s->ty->complete && ty->complete))
            s->ty = ty;
        else if (ty->kind == TY_FUNC && !ty->oldstyle)
            s->ty = ty;
    } else {
        s = new_sym(name, SK_VAR, ty);
        s->is_static = storage == KW(KW_STATIC);
        s->loc = loc;
        gsyms[name] = s;
    }
    /* declared at file scope with external linkage in so many words: not static, not inline, not extern
       (an extern after a static keeps the static's linkage) */
    if (!opt_cxx && storage != KW(KW_STATIC) && storage != KW(KW_EXTERN) && level == 0 && !s->is_static)
        s->ext_said = 1;
    return s;
}

static void func_def(Sym *s, Type *ty, u32 loc);
static int def_extern_inline; /* the definition being read is "extern inline": for inlining only */

/* What must be done when a scope is left: in C++, releasing lock guards (fn is the function to call);
   and giving back the stack that the scope's variable length arrays took (fn is null and the slot
   holds the stack pointer from before the first of them). */
typedef struct Cleanup {
    u32 level;
    u32 slot; /* holds the argument */
    Sym *fn;
} Cleanup;

static Cleanup cleanups[64];
static u32 ncleanup;
static u32 break_level, cont_level; /* the scopes that break and continue leave for */

/* Emits the cleanups of the scopes deeper than `above`, innermost first; they stay registered. */
static void cleanups_run(u32 above)
{
    u32 k;
    for (k = ncleanup; k-- > 0;)
        if (cleanups[k].level > above) {
            u32 arg;
            if (!cleanups[k].fn && (!above || !F->cur))
                continue; /* a return frees the stack by itself */
            arg = ir_load(F, IT_I64, M_64, ir_slot_addr(F, cleanups[k].slot, 0));
            if (!cleanups[k].fn) /* give back the variable length arrays of the scope */
                ir_call(F, IT_VOID, ir_const(F, IT_I64, 2), &arg, 1, 1, IF_ALLOCA);
            else
                ir_call(F, IT_VOID, ir_addr(F, sym_obj(cleanups[k].fn), 0), &arg, 1, 0xffffffffU, 0);
        }
}

static void ret_ins(u32 v)
{
    if (ncleanup)
        cleanups_run(0);
    ir_ret(F, v);
}

static Sym *named_func(const char *name)
{
    u32 id = intern_cstr(name);
    Sym *s;
    names_reserve(id);
    s = gsyms[id];
    if (!s || s->kind != SK_VAR || s->ty->kind != TY_FUNC)
        error_at(tok.loc, "'%s' must be declared before it is needed", name);
    return s;
}

/* The constructors of a class, which are functions named after it; 0 if it has none. */
static Sym *ctor_set(Type *t)
{
    char nm[300];
    u32 id;
    if (!opt_cxx || !type_is_record(t) || !t->canon->tag)
        return 0;
    sprintf(nm, "__ct_%.250s", intern_str(t->canon->tag));
    id = intern_cstr(nm);
    return id < names_cap ? gsyms[id] : 0;
}

/* Calls the constructor of the set that fits the arguments; the result is the object. */
static void ctor_call(Expr *e, Sym *set, Expr *av, u32 n, u32 loc)
{
    static Expr none[1];
    Sym *f = overload_pick(set, 0, av, n, loc);
    set_expr(e, f->ty, ir_addr(F, sym_obj(f), 0), 0);
    call_pre = av ? av : none;
    call_npre = n;
    call_sym = f;
    call(e);
}

/* type name(arguments);   the '(' is the current token, s the variable */
static void paren_init(Sym *s, Type *ty, u32 loc)
{
    Expr av[32], lv, e;
    u32 n;
    Sym *cs = ctor_set(ty);
    next();
    n = parse_args(av, 32);
    set_expr(&lv, unqual(ty), ir_slot_addr(F, s->slot, 0), 1);
    if (type_is_record(ty) && ty->canon->guard) {
        u32 a;
        Sym *lock = named_func("__mcc_guard_lock");
        if (n != 1 || !av[0].lval)
            error_at(loc, "a lock guard is made from one mutex");
        a = av[0].v;
        ir_store(F, M_64, ir_slot_addr(F, s->slot, 0), a);
        ir_call(F, IT_VOID, ir_addr(F, sym_obj(lock), 0), &a, 1, 0xffffffffU, 0);
        if (ncleanup == 64)
            error_at(loc, "too many lock guards");
        cleanups[ncleanup].level = level;
        cleanups[ncleanup].slot = s->slot;
        cleanups[ncleanup++].fn = named_func("__mcc_guard_unlock");
        return;
    }
    if (cs) {
        ctor_call(&e, cs, av, n, loc);
    } else {
        if (n != 1)
            error_at(loc, "no constructor takes these arguments");
        e = av[0];
        rvalue(&e);
    }
    assign(&lv, &e);
}

/* A constructor in a class body: name(parameters) : member(value), ... { }   the '(' is the current
   token. It becomes a function that returns the object, read once the class is complete. */
static void ctor_decl(Type *t)
{
    Token *params, *buf = 0, tk, *out;
    u32 np, n = 0, cap = 0, k, loc = tok.loc;
    char nm[300];
    u32 tag = t->canon->tag, r = intern_cstr("__r");
#define PUT(K, V) do { \
        if (n == cap) { cap = cap ? cap * 2 : 64; buf = (Token *)xrealloc(buf, cap * sizeof(Token)); } \
        memset(&tk, 0, sizeof tk); tk.kind = (u8)(K); tk.v = (V); tk.loc = loc; buf[n++] = tk; \
    } while (0)
    if (!tag)
        error_at(loc, "a class with a constructor needs a name");
    sprintf(nm, "__ct_%.250s", intern_str(tag));
    params = grab_balanced(&np);
    PUT(KW(KW_STATIC), 0);
    PUT(KW(KW_INLINE), 0);
    if (opt_cuda) {
        PUT(KW(KW_ATTRIBUTE), 0); PUT(T_LPAREN, 0); PUT(T_LPAREN, 0);
        PUT(T_IDENT, intern_cstr("host")); PUT(T_COMMA, 0); PUT(T_IDENT, intern_cstr("device"));
        PUT(T_RPAREN, 0); PUT(T_RPAREN, 0);
    }
    PUT(T_IDENT, tag);
    PUT(T_IDENT, intern_cstr(nm));
    for (k = 0; k < np; k++) {
        if (n == cap) { cap = cap ? cap * 2 : 64; buf = (Token *)xrealloc(buf, cap * sizeof(Token)); }
        buf[n++] = params[k];
    }
    PUT(T_LBRACE, 0);
    PUT(T_IDENT, tag); PUT(T_IDENT, r); PUT(T_SEMI, 0);
    if (accept(T_COLON)) {
        for (;;) {
            Token *ev;
            u32 ne;
            if (tok.kind != T_IDENT)
                error_at(tok.loc, "expected a member name");
            PUT(T_IDENT, r); PUT(T_DOT, 0); PUT(T_IDENT, tok.v); PUT(T_ASSIGN, 0);
            next();
            if (tok.kind != T_LPAREN && tok.kind != T_LBRACE)
                error_at(tok.loc, "expected '('");
            ev = grab_balanced(&ne);
            ev[0].kind = T_LPAREN;
            ev[ne - 1].kind = T_RPAREN;
            for (k = 0; k < ne; k++) {
                if (n == cap) { cap = cap ? cap * 2 : 64; buf = (Token *)xrealloc(buf, cap * sizeof(Token)); }
                buf[n++] = ev[k];
            }
            PUT(T_SEMI, 0);
            if (!accept(T_COMMA))
                break;
        }
    }
    if (tok.kind != T_LBRACE || peek()->kind != T_RBRACE)
        error_at(tok.loc, "only constructors that just initialize members are supported");
    next();
    next();
    PUT(KW(KW_RETURN), 0); PUT(T_IDENT, r); PUT(T_SEMI, 0);
    PUT(T_RBRACE, 0);
#undef PUT
    out = (Token *)arena_alloc(&A, n * sizeof(Token));
    memcpy(out, buf, n * sizeof(Token));
    free(buf);
    pend_add(0, 0, 0, 0);
    {
        Pend *p = pend_head;
        while (p->next)
            p = p->next;
        p->raw = out;
        p->nraw = n;
    }
}

/* ---- C++: declarations ---- */

static int explicit_inst;  /* reading "template declaration;": an explicit instantiation */
static int extern_inst;    /* ... after "extern": the instance is another unit's to generate */
static int spec_fn;        /* reading "template <> declaration": an explicit specialization */
static int has_decl_targs; /* the declarator's name had template arguments, now in decl_targs */
static TArgs decl_targs;
static Sym *inst_sym;      /* the function the next declaration defines: an instance of a template */
static Sym **forced;       /* explicitly instantiated: generated whether used or not */
static u32 nforced, capforced;
static void top_item(void);

/* Skips a bracketed group: the current token opens it. */
static void skip_balanced(void)
{
    u32 depth = 0;
    for (;;) {
        int k = tok.kind;
        if (k == T_EOF)
            error_at(tok.loc, "unexpected end of file");
        next();
        if (k == T_LPAREN || k == T_LBRACK || k == T_LBRACE)
            depth++;
        else if ((k == T_RPAREN || k == T_RBRACK || k == T_RBRACE) && --depth == 0)
            return;
    }
}

/* Skips a statement without reading it as code: the branch "if constexpr" does not take. */
static void skip_statement(void)
{
    if (tok.kind == T_IDENT && id_mcc_unroll && tok.v == id_mcc_unroll) {
        /* #pragma unroll [n] before a loop */
        next();
        while (tok.kind != KW(KW_FOR) && tok.kind != KW(KW_WHILE) && tok.kind != KW(KW_DO) && tok.kind != T_EOF) {
            if (tok.kind == T_LPAREN)
                skip_balanced();
            else
                next();
        }
    }
    switch (tok.kind) {
    case T_LBRACE:
        skip_balanced();
        return;
    case KW(KW_IF):
        next();
        if (tok.kind == T_IDENT && tok.v == id_constexpr)
            next();
        skip_balanced();
        skip_statement();
        if (accept(KW(KW_ELSE)))
            skip_statement();
        return;
    case KW(KW_WHILE): case KW(KW_SWITCH): case KW(KW_FOR):
        next();
        skip_balanced();
        skip_statement();
        return;
    case KW(KW_DO):
        next();
        skip_statement();
        expect(KW(KW_WHILE));
        skip_balanced();
        expect(T_SEMI);
        return;
    }
    while (tok.kind != T_SEMI) {
        if (tok.kind == T_EOF)
            error_at(tok.loc, "unexpected end of file");
        if (tok.kind == T_LPAREN || tok.kind == T_LBRACK || tok.kind == T_LBRACE)
            skip_balanced();
        else
            next();
    }
    next();
}

/* template <> struct name<arguments> { ... };   or   template <> a function */
static void template_spec(void)
{
    if (tok.kind == KW(KW_STRUCT) || tok.kind == KW(KW_UNION) || (tok.kind == T_IDENT && tok.v == id_class)) {
        int kind = tok.kind == KW(KW_UNION) ? TY_UNION : TY_STRUCT;
        Sym *s;
        TArgs a;
        TInst *ti;
        Tmpl *t;
        next();
        s = tok.kind == T_IDENT ? lookup(tok.v) : 0;
        if (!s || s->kind != SK_TEMPLATE || !s->is_ctmpl)
            error_at(tok.loc, "expected the name of a class template");
        t = s->tmpl;
        next();
        if (tok.kind != T_LT)
            error_at(tok.loc, "expected '<'");
        parse_targs(&a);
        if (a.n > t->nparams || !targs_defaults(t, &a))
            error_at(tok.loc, "wrong number of arguments for template '%s'", intern_str(t->name));
        ti = inst_find(t, &a, 1);
        if (!ti->ty) {
            Buf b;
            memset(&b, 0, sizeof b);
            mg_s(&b, intern_str(t->name));
            mg_s(&b, "I");
            mg_s(&b, intern_str(ti->key));
            mg_s(&b, "E");
            ti->ty = type_record(kind, intern((const char *)b.p, b.len));
            ti->ty->ctm = t;
            ti->ty->cti = ti;
            buf_free(&b);
        }
        ti->spec = 1;
        if (tok.kind == T_LBRACE) {
            rec_resume = ti->ty;
            record_spec();
        }
        expect(T_SEMI);
        return;
    }
    spec_fn = 1;
    declaration(1);
    spec_fn = 0;
}

static void template_decl(void)
{
    TParam params[MAX_TARGS];
    Tmpl *t;
    Token *buf = 0;
    u32 np = 0, n = 0, cap = 0, depth = 0, nhead = 0, k, name = 0, nfp = 0, loc = tok.loc;
    int is_class, has_body = 0, rkind = TY_STRUCT;
    Sym *s, *c;

    next();
    if (tok.kind != T_LT) {
        explicit_inst = 1;
        declaration(1);
        explicit_inst = 0;
        return;
    }
    next();
    if (tok.kind == T_GT) {
        next();
        template_spec();
        return;
    }
    push_scope(); /* a parameter can be used by those after it */
    for (;;) {
        TParam *p = &params[np];
        Sym *ps;
        if (np == MAX_TARGS)
            error_at(tok.loc, "too many template parameters");
        memset(p, 0, sizeof *p);
        if (tok.kind == T_IDENT && !lookup(tok.v) && (tok.v == id_class || tok.v == id_typename)) {
            next();
            p->is_type = 1;
            if (tok.kind == T_IDENT) {
                p->name = tok.v;
                next();
            }
            ps = new_sym(p->name, SK_TYPEDEF, type_tparam(np));
        } else {
            int st;
            Type *bt = declspec(&st);
            p->vty = declarator(bt, &p->name);
            ps = new_sym(p->name, SK_VAR, unqual(p->vty));
            ps->cv = 1;
            ps->val = 1;
        }
        if (p->name)
            bind(ps);
        if (accept(T_ASSIGN)) {
            Token *d = 0;
            u32 nd = 0, capd = 0, ang = 0, par = 0;
            for (;;) {
                int kk = tok.kind;
                if (kk == T_EOF)
                    error_at(tok.loc, "unexpected end of file");
                if (!par && !ang && (kk == T_COMMA || kk == T_GT || kk == T_SHR))
                    break;
                if (kk == T_LPAREN || kk == T_LBRACK)
                    par++;
                else if (kk == T_RPAREN || kk == T_RBRACK)
                    par--;
                else if (!par && kk == T_LT)
                    ang++;
                else if (!par && kk == T_GT)
                    ang--;
                if (nd == capd) {
                    capd = capd ? capd * 2 : 16;
                    d = (Token *)xrealloc(d, capd * sizeof(Token));
                }
                d[nd++] = tok;
                next();
            }
            p->def = with_semi(d, nd);
            p->ndef = nd;
            free(d);
        }
        np++;
        if (!accept(T_COMMA))
            break;
    }
    pop_scope();
    close_angle();

    /* the declaration, kept as tokens */
    is_class = tok.kind == KW(KW_STRUCT) || tok.kind == KW(KW_UNION) || (tok.kind == T_IDENT && tok.v == id_class);
    if (is_class) {
        Token *p2;
        rkind = tok.kind == KW(KW_UNION) ? TY_UNION : TY_STRUCT;
        if (peek()->kind != T_IDENT)
            error_at(loc, "expected a name for the class template");
        name = peek()->v;
        p2 = peek();
        (void)p2;
    }
    for (;;) {
        int kk = tok.kind;
        if (kk == T_EOF)
            error_at(loc, "unexpected end of file in a template");
        if (n == cap) {
            cap = cap ? cap * 2 : 128;
            buf = (Token *)xrealloc(buf, cap * sizeof(Token));
        }
        buf[n++] = tok;
        if (kk == T_LPAREN || kk == T_LBRACK) {
            depth++;
        } else if (kk == T_RPAREN || kk == T_RBRACK) {
            depth--;
        } else if (!depth && kk == T_SEMI) {
            if (!has_body)
                nhead = n - 1;
            break;
        } else if (!depth && kk == T_LBRACE) {
            u32 braces = 1;
            has_body = 1;
            nhead = n - 1;
            while (braces) {
                next();
                if (tok.kind == T_EOF)
                    error_at(loc, "unexpected end of file in a template");
                if (n == cap) {
                    cap *= 2;
                    buf = (Token *)xrealloc(buf, cap * sizeof(Token));
                }
                buf[n++] = tok;
                if (tok.kind == T_LBRACE)
                    braces++;
                else if (tok.kind == T_RBRACE)
                    braces--;
            }
            if (!is_class)
                break;
        }
        next();
    }
    next();

    t = (Tmpl *)arena_alloc(&A, sizeof(Tmpl));
    t->params = (TParam *)arena_alloc(&A, np * sizeof(TParam));
    memcpy(t->params, params, np * sizeof(TParam));
    t->nparams = np;
    t->toks = (Token *)arena_alloc(&A, n * sizeof(Token));
    memcpy(t->toks, buf, n * sizeof(Token));
    t->ntoks = n;
    t->nhead = nhead;
    t->head = with_semi(buf, nhead);
    t->has_body = (u8)has_body;
    t->is_class = (u8)is_class;
    t->rkind = (u8)rkind;
    t->hide = hide;

    if (is_class) {
        if (n > 2 && buf[2].kind == T_LT)
            error_at(loc, "partial specializations of class templates are not supported");
        free(buf);
        t->name = name;
        s = lookup(name);
        if (s && s->kind == SK_TEMPLATE && s->is_ctmpl) {
            if (has_body && !s->tmpl->toks) {
                t->insts = s->tmpl->insts;
                s->tmpl = t;
            }
            return;
        }
        if (!has_body)
            t->toks = 0;
        s = new_sym(name, SK_TEMPLATE, ty_void);
        s->is_ctmpl = 1;
        s->tmpl = t;
        bind(s);
        return;
    }

    /* a function: its name is the identifier before the parameter list */
    for (k = 0; k + 1 < nhead && !name; k++) {
        if (buf[k].kind == KW(KW_ATTRIBUTE) && buf[k + 1].kind == T_LPAREN) {
            u32 d = 0;
            for (k++; k < nhead; k++) {
                if (buf[k].kind == T_LPAREN)
                    d++;
                else if (buf[k].kind == T_RPAREN && --d == 0)
                    break;
            }
            continue;
        }
        if (buf[k].kind == T_IDENT && buf[k + 1].kind == T_LPAREN && buf[k].v != id_decltype) {
            u32 d = 0, j;
            name = buf[k].v;
            for (j = k + 1; j < nhead; j++) {
                if (buf[j].kind == T_LPAREN || buf[j].kind == T_LBRACK || buf[j].kind == T_LT) {
                    d++;
                } else if (buf[j].kind == T_RPAREN || buf[j].kind == T_RBRACK || buf[j].kind == T_GT) {
                    if (--d == 0)
                        break;
                } else if (d == 1 && buf[j].kind == T_COMMA) {
                    nfp++;
                } else if (d == 1 && !nfp && buf[j].kind != KW(KW_VOID)) {
                    nfp = 1;
                }
            }
        }
    }
    free(buf);
    if (!name)
        error_at(loc, "this kind of template is not supported");
    t->name = name;
    t->nfparams = nfp;
    names_reserve(name);
    for (c = gsyms[name]; c; c = c->over) {
        if (c->kind == SK_TEMPLATE && !c->is_ctmpl && c->tmpl->nparams == np && c->tmpl->nfparams == nfp) {
            /* declared before: this may be its definition */
            Tmpl *o = c->tmpl;
            if (has_body && o->has_body)
                continue; /* two definitions: overloads that differ in their parameters' types */
            if (has_body && !o->has_body) {
                TInst *ti;
                o->toks = t->toks;
                o->ntoks = t->ntoks;
                o->nhead = t->nhead;
                o->head = t->head;
                o->params = t->params;
                o->has_body = 1;
                for (ti = o->insts; ti; ti = ti->next)
                    if (ti->fn && !ti->queued && !ti->spec) {
                        ti->queued = 1;
                        pend_add(o, ti, 0, ti->fn);
                    }
            }
            return;
        }
    }
    s = new_sym(name, SK_TEMPLATE, ty_void);
    s->tmpl = t;
    if (gsyms[name]) {
        for (c = gsyms[name]; c->over; c = c->over)
            ;
        c->over = s;
    } else {
        gsyms[name] = s;
        if (!lookup(name))
            bind(s);
    }
}

/* The function that "name<arguments>" in a declaration stands for: an explicit
   specialization being declared, or an explicit instantiation asked for. */
static Sym *spec_or_inst(u32 name, Type *ty, int is_inline, u32 loc)
{
    Sym *c, *fn;
    Tmpl *t = 0;
    TArgs a = decl_targs;
    TInst *ti;
    names_reserve(name);
    for (c = gsyms[name]; c; c = c->over)
        if (c->kind == SK_TEMPLATE && !c->is_ctmpl && c->tmpl->nparams >= a.n &&
            (!t || (c->tmpl->nfparams == ty->nparams && t->nfparams != ty->nparams)))
            t = c->tmpl;
    if (!t)
        error_at(loc, "'%s' is not a function template", intern_str(name));
    if (a.n < t->nparams && !targs_defaults(t, &a))
        error_at(loc, "the template arguments of '%s' must be written out", intern_str(name));
    if (explicit_inst && extern_inst) {
        ti = inst_find(t, &a, 1);
        if (ti->fn)
            return ti->fn; /* in use already: this unit has its own */
        fn = fn_inst(t, &a);
        if (ti->queued && !fn->is_inline && !(fn->aflags & AT_ALWAYS_INLINE)) {
            ti->ext = 1;
            fn->is_static = 0;
        }
        return fn;
    }
    if (explicit_inst) {
        fn = fn_inst(t, &a);
        ti = inst_find(t, &a, 1);
        if (ti->ext) {
            ti->ext = 0;
            pend_add(t, ti, 0, fn);
        }
        fn->is_static = 0;
        if (fn->objsym != NOSYM)
            O->syms[fn->objsym].global = 1;
        if (nforced == capforced) {
            capforced = capforced ? capforced * 2 : 16;
            forced = (Sym **)xrealloc(forced, capforced * sizeof(Sym *));
        }
        forced[nforced++] = fn;
        return fn;
    }
    ti = inst_find(t, &a, 1);
    if (!ti->fn) {
        fn = new_sym(name, SK_VAR, ty);
        fn->asmname = mg_func(name, t, ti, ty);
        fn->is_static = (u8)(is_inline != 0);
        ti->fn = fn;
    }
    ti->spec = 1;
    return ti->fn;
}

/* Declarations only C++ has. Returns 1 if the current token began one, which has been read. */
static int cxx_decl(void)
{
    if (tok.kind == KW(KW_EXTERN) && peek()->kind == T_IDENT && peek()->v == id_template && !lookup(id_template)) {
        /* extern template: this instance is another unit's to generate; uses here refer to it */
        next();
        if (peek()->kind == KW(KW_STRUCT) || peek()->kind == KW(KW_UNION) || peek()->kind == T_LT ||
            (peek()->kind == T_IDENT && peek()->v == id_class)) {
            while (tok.kind != T_SEMI && tok.kind != T_EOF)
                next();
            expect(T_SEMI);
            return 1;
        }
        extern_inst = 1;
        template_decl();
        extern_inst = 0;
        return 1;
    }
    if (tok.kind == KW(KW_EXTERN) && peek()->kind == T_STR) {
        next();
        next();
        extern_c++;
        if (accept(T_LBRACE)) {
            while (tok.kind != T_RBRACE) {
                if (tok.kind == T_EOF)
                    error_at(tok.loc, "expected '}'");
                top_item();
            }
            next();
        } else {
            top_item();
        }
        extern_c--;
        return 1;
    }
    if (tok.kind == KW(KW_INLINE) && peek()->kind == T_IDENT && peek()->v == id_namespace)
        next();
    if (tok.kind != T_IDENT || lookup(tok.v))
        return 0;
    if (tok.v == id_namespace) {
        int anon = 1;
        next();
        while (tok.kind == T_IDENT) {
            ns_add(tok.v);
            anon = 0;
            next();
            if (tok.kind == T_SCOPE)
                next();
        }
        expect(T_LBRACE);
        anon_ns += anon;
        while (tok.kind != T_RBRACE) {
            if (tok.kind == T_EOF)
                error_at(tok.loc, "expected '}'");
            top_item();
        }
        next();
        anon_ns -= anon;
        return 1;
    }
    if (tok.v == id_using) {
        cxx_using(0);
        return 1;
    }
    if (tok.v == id_template) {
        template_decl();
        return 1;
    }
    return 0;
}

/* auto &name = object;  the '&' is the current token */
static void auto_ref(u32 loc)
{
    Expr e;
    Sym *s;
    u32 name;
    next();
    if (tok.kind != T_IDENT)
        error_at(loc, "expected identifier");
    name = tok.v;
    next();
    expect(T_ASSIGN);
    if (!level)
        error_at(loc, "a reference at file scope is not supported");
    assign_expr(&e);
    if (!e.lval) {
        rvalue(&e);
        ref_addr(&e, e.ty);
    }
    s = new_sym(name, SK_VAR, e.ty);
    s->local = 1;
    s->byref = 1;
    s->slot = ir_new_slot(F, 8, 8);
    ir_store(F, M_64, ir_slot_addr(F, s->slot, 0), e.v);
    bind(s);
}

/* type &name = object;  the '=' is the current token */
static void local_ref(u32 name, Type *bt, u32 loc)
{
    Expr e;
    Sym *s;
    if (!level)
        error_at(loc, "a reference at file scope is not supported");
    expect(T_ASSIGN);
    ref_bind = 1;
    assign_expr(&e);
    ref_bind = 0;
    ref_addr(&e, bt);
    s = new_sym(name, SK_VAR, bt);
    s->local = 1;
    s->byref = 1;
    s->slot = ir_new_slot(F, 8, 8);
    ir_store(F, M_64, ir_slot_addr(F, s->slot, 0), e.v);
    bind(s);
}

/* const type name = value;  after the '='. A value known here makes the name a constant
   with no storage; otherwise (in a function) it is an ordinary variable. */
static void const_decl(u32 name, Type *ty, int must, u32 loc)
{
    Sym *s = new_sym(name, SK_VAR, unqual(ty)), *old = lookup(name);
    if (old && old->level == level && level > 0)
        error_at(loc, "redeclaration of '%s'", intern_str(name));
    if (must && level == 0) {
        /* at file scope the value may have to be worked out when the program starts */
        Token *it = 0, *raw, tk;
        u32 ni = 0, cap = 0, depth = 0, k, n = 0;
        static u32 seq;
        char nm[40];
        for (;;) {
            int kd = tok.kind;
            if (kd == T_EOF || (!depth && (kd == T_COMMA || kd == T_SEMI)))
                break;
            if (kd == T_LPAREN || kd == T_LBRACK || kd == T_LBRACE)
                depth++;
            else if (kd == T_RPAREN || kd == T_RBRACK || kd == T_RBRACE)
                depth--;
            if (ni == cap) {
                cap = cap ? cap * 2 : 32;
                it = (Token *)xrealloc(it, cap * sizeof(Token));
            }
            it[ni++] = tok;
            next();
        }
        replay(with_semi(it, ni), ni + 1);
        if (cv_parse(s, ty)) {
            expect(T_SEMI);
        } else {
            expect(T_SEMI);
            if (opt_target != TARGET_LINUX)
                error_at(loc, "the initializer of '%s' is not a constant expression", intern_str(name));
            s->is_static = 1;
            s->objsym = obj_add_sym(O, 0, SEC_UNDEF, 0, 0);
            sym_align(s->objsym, s->ty);
            define_data(s, 0);
            raw = (Token *)arena_alloc(&A, (ni + 24) * sizeof(Token));
#define PUT(K, V) do { memset(&tk, 0, sizeof tk); tk.kind = (u8)(K); tk.v = (V); tk.loc = loc; raw[n++] = tk; } while (0)
            sprintf(nm, "__dyninit_%u", seq++);
            PUT(KW(KW_STATIC), 0);
            PUT(KW(KW_ATTRIBUTE), 0); PUT(T_LPAREN, 0); PUT(T_LPAREN, 0);
            PUT(T_IDENT, intern_cstr("constructor"));
            PUT(T_RPAREN, 0); PUT(T_RPAREN, 0);
            PUT(KW(KW_VOID), 0); PUT(T_IDENT, intern_cstr(nm)); PUT(T_LPAREN, 0); PUT(KW(KW_VOID), 0); PUT(T_RPAREN, 0);
            PUT(T_LBRACE, 0);
            PUT(T_IDENT, name); PUT(T_ASSIGN, 0); PUT(T_LPAREN, 0);
            for (k = 0; k < ni; k++)
                raw[n++] = it[k];
            PUT(T_RPAREN, 0); PUT(T_SEMI, 0);
            PUT(T_RBRACE, 0);
#undef PUT
            {
                Pend *pd = pend_add(0, 0, 0, 0);
                pd->raw = raw;
                pd->nraw = n;
            }
        }
        free(it);
    } else if (must) {
        if (!cv_parse(s, ty))
            error_at(loc, "the initializer of '%s' is not a constant expression", intern_str(name));
    } else {
        Expr e;
        u64 iv = 0;
        double fv = 0;
        assign_expr(&e);
        rvalue(&e);
        if (!type_is_scalar(e.ty))
            error_at(loc, "invalid initializer");
        convert(&e, s->ty);
        if (type_is_int(ty) && ir_is_const(F, e.v, &iv)) {
            s->cv = 1;
            s->val = (i64)iv;
        } else if (type_is_float(ty) && ir_is_fconst(F, e.v, &fv)) {
            s->cv = 2;
            s->fval = fv;
        } else {
            s->local = 1;
            s->slot = ir_new_slot(F, type_size(ty), type_align(ty));
            store_val(s->ty, ir_slot_addr(F, s->slot, 0), e.v);
        }
    }
    bind(s);
}

/* Returns 1 if it parsed a function definition. */
static void static_assert_decl(void)
{
    u32 loc = tok.loc;
    i64 v;
    next();
    expect(T_LPAREN);
    v = const_int_expr();
    if (accept(T_COMMA)) {
        Buf b;
        memset(&b, 0, sizeof b);
        if (tok.kind != T_STR)
            error_at(tok.loc, "expected a string");
        string_literal(&b);
        if (!v)
            error_at(loc, "static assertion failed: %s", (const char *)b.p);
        buf_free(&b);
    } else if (!v) {
        error_at(loc, "static assertion failed");
    }
    expect(T_RPAREN);
    expect(T_SEMI);
}

static Sym **aliased; /* symbols that are other names for something defined here */
static u32 naliased;

static void sym_attrs(Sym *s, const Attr *a, int is_inline, int storage)
{
    s->aflags |= a->flags;
    if (a->maxntid)
        s->maxntid = a->maxntid;
    if (a->cluster)
        s->cluster = a->cluster;
    if (a->maxnreg)
        s->maxnreg = a->maxnreg;
    if (a->fmt)
        s->fmt = a->fmt;
    if (a->section)
        s->section = a->section;
    if (a->alias && !s->alias) {
        s->alias = a->alias;
        if ((naliased & (naliased - 1)) == 0)
            aliased = (Sym **)xrealloc(aliased, (naliased ? naliased * 2 : 1) * sizeof(Sym *));
        aliased[naliased++] = s;
    }
    if (a->asmname) {
        /* a later declaration may still name the symbol (the GNU C library's headers:
           extern __typeof (f) f __asm__ ("g"), where the typeof alone has made f's symbol) */
        if (s->asmname != a->asmname && s->objsym != NOSYM && !s->defined && s->ty && s->ty->kind == TY_FUNC)
            s->objsym = NOSYM;
        s->asmname = a->asmname;
    }
    if (is_inline)
        s->is_inline = 1;
    /* C++17 inline variable: one object for the program though every unit that includes it defines it (ufsm_dev.cuh's map):
       a weak definition, where a strong one in each object was a duplicate symbol at the link */
    if (is_inline && opt_cxx && s->kind == SK_VAR && s->ty && s->ty->kind != TY_FUNC && storage != KW(KW_STATIC))
        s->aflags |= AT_WEAK;
    if (storage == KW(KW_EXTERN))
        s->is_extern = 1;
    if (storage == KW(KW_REGISTER))
        s->aflags |= AT_REGISTER;
    if ((s->aflags & AT_ERROR) && !s->local && s->objsym != NOSYM)
        O->syms[s->objsym].trap = 1;
    if ((s->aflags & AT_WEAK) && !s->local && s->objsym != NOSYM)
        O->syms[s->objsym].weak = 1; /* the symbol was made by an earlier use */
    if ((s->aflags & (AT_HIDDEN | AT_PROTECTED | AT_VISDEFAULT)) && !s->local && s->objsym != NOSYM)
        O->syms[s->objsym].hidden = (u8)(s->aflags & AT_HIDDEN ? 2 : s->aflags & AT_PROTECTED ? 3 : 4);
    if (opt_cuda && (s->aflags & AT_CONSTANT) && s->objsym != NOSYM && s->kind == SK_VAR && s->ty && s->ty->kind != TY_FUNC)
        ptx_constant(s->objsym); /* (made by an earlier use) */
}

static int declaration(int file_scope)
{
    int ms_here = 0;
    int storage, is_inline, is_auto, is_cx = 0, targs_here, tls, noret_here;
    Sym *mem_here;
    Type *base;
    u32 loc = tok.loc;
    Attr at0;

    if (tok.kind == KW(KW_STATIC_ASSERT)) {
        static_assert_decl();
        return 0;
    }
    if (opt_cxx && cxx_decl())
        return 0;
    base = declspec(&storage);
    at0 = ds_attr;
    is_inline = ds_inline;
    noret_here = ds_noret;
    is_auto = ds_auto;
    is_cx = ds_constexpr;
    tls = ds_tls;
    if (tls && opt_target != TARGET_LINUX)
        error_at(loc, "thread-local storage is only supported for Linux targets");
    if (accept(T_SEMI))
        return 0;
    for (;;) {
        u32 name = 0;
        Type *ty;
        Sym *s;
        Attr at = at0;
        u32 vla;
        memset(&dcl_attr, 0, sizeof dcl_attr);
        if (tok.kind == KW(KW_ATTRIBUTE)) { /* GNU: int a, __attribute__((unused)) *b; */
            Attr skip;
            attributes(&skip);
        }
        last_pdef = 0;
        has_decl_targs = 0;
        decl_member = 0;
        if (opt_cxx && is_auto) {
            if (tok.kind == T_AMP || tok.kind == T_ANDAND) {
                auto_ref(loc);
                goto next_d;
            }
            while (tok.kind == T_STAR)
                next(); /* auto *p: the initializer says as much */
        }
        if (is_auto && tok.kind == T_IDENT) {
            name = tok.v;
            next();
            if (opt_cxx && tok.kind == T_ASSIGN && peek()->kind == T_LBRACK) {
                /* a lambda: the variable is only a name for it */
                Expr le;
                next();
                lambda_expr(&le);
                s = new_sym(name, SK_VAR, le.ty);
                s->local = 1;
                s->slot = ir_new_slot(F, 1, 1);
                bind(s);
                goto next_d;
            }
            ty = auto_type();
            if (opt_cxx && base->quals)
                ty = type_qual(ty, base->quals);
            vla_len = 0;
        } else {
            param_mstatic = 0;
            ty = declarator(base, &name);
            ms_here = param_mstatic && ty->kind == TY_FUNC;
            param_mstatic = 0;
        }
        targs_here = has_decl_targs;
        has_decl_targs = 0;
        mem_here = decl_member;
        decl_member = 0;
        vla = ty->kind == TY_ARRAY ? vla_len : 0;
        if (ty->kind == TY_ARRAY && ty->vslot && !vla)
            vla = 1; /* an array of arrays whose length is not constant */
        at.flags |= dcl_attr.flags;
        if (dcl_attr.section)
            at.section = dcl_attr.section;
        if (dcl_attr.alias)
            at.alias = dcl_attr.alias;
        decl_suffix(&at);
        if (at.align > at0.align || at.mode != at0.mode || at.vecsize != at0.vecsize)
            ty = attr_type(ty, &at);
        loc = tok.loc;
        if (!name)
            error_at(loc, "expected identifier");
        if (!opt_cxx && storage != KW(KW_TYPEDEF) && ty->kind != TY_FUNC) {
            /* C23 6.7.5, 6.7.1: function specifiers are of functions; a file-scope object has no auto or register (but GNU's
               global register variable, named by asm); a block's extern object has no initializer (6.7.10) */
            if (is_inline || noret_here)
                error_at(loc, "'%s' on '%s', which is not a function", is_inline ? "inline" : "_Noreturn", intern_str(name));
            if (file_scope && (storage == KW(KW_AUTO) || (storage == KW(KW_REGISTER) && !at.asmname)))
                error_at(loc, "'%s' at file scope", storage == KW(KW_AUTO) ? "auto" : "register");
            if (!file_scope && storage == KW(KW_EXTERN) && tok.kind == T_ASSIGN)
                error_at(loc, "the block-scope extern declaration of '%s' has an initializer", intern_str(name));
        }
        if (opt_cxx && storage != KW(KW_TYPEDEF) && ty->kind != TY_FUNC && !(at.flags & AT_SHARED)) {
            if (ty->kind == TY_REF) {
                local_ref(name, ty->base, loc);
                goto next_d;
            }
            if (tok.kind == T_ASSIGN && (ty->quals & Q_CONST) && !(ty->quals & Q_VOLATILE) &&
                (type_is_int(ty) || type_is_float(ty)) && storage != KW(KW_EXTERN) && !at.section) {
                next();
                const_decl(name, ty, file_scope || storage == KW(KW_STATIC) || F == const_func, loc);
                goto next_d;
            }
            if ((is_cx || tls) && !file_scope && !storage)
                storage = KW(KW_STATIC); /* a constant table; thread_local in a block means static too */
            if (file_scope && !storage &&
                ((ty->quals & Q_CONST) || (ty->kind == TY_ARRAY && (ty->base->quals & Q_CONST))))
                storage = KW(KW_STATIC); /* constants have internal linkage */
        }
        if (!opt_cxx && is_cx && storage != KW(KW_TYPEDEF) && ty->kind != TY_FUNC) {
            /* C23: a constexpr object. It is const, a static object of the unit whatever the scope (a block's would be
               the same bytes at each entry), and every expression of its initializer is a constant (cx_exact). */
            if (storage == KW(KW_EXTERN) || tls)
                error_at(loc, "the constexpr object '%s' cannot be extern or thread_local", intern_str(name));
            if ((ty->quals | base->quals) & (Q_VOLATILE | Q_ATOMIC))
                error_at(loc, "the constexpr object '%s' cannot be volatile or _Atomic", intern_str(name));
            if (tok.kind != T_ASSIGN)
                error_at(loc, "the constexpr object '%s' has no initializer", intern_str(name));
            if (vla)
                error_at(loc, "the constexpr object '%s' is an array of a length that is not constant", intern_str(name));
            if (ty->kind == TY_PTR)
                ty = type_qual(ty, Q_CONST);
            storage = KW(KW_STATIC);
        }
        if (opt_cuda && (at.flags & AT_SHARED) && storage != KW(KW_TYPEDEF) && ty->kind != TY_FUNC) {
            /* CUDA: one object for each block of threads, declared in the PTX module */
            /* (named after its function and its place in it, not the unit's count: a kernel's PTX is then the same text
               whatever else its module holds, and a JIT's cache of kernel texts finds it again) */
            char nm[300];
            if (strcmp(shared_fn, cur_fn_name))
                shared_fn = cur_fn_name, shared_seq = 0;
            if (*cur_fn_name)
                sprintf(nm, "%.120s__%.120s__sh%u", cur_fn_name, intern_str(name), shared_seq++);
            else
                sprintf(nm, "%.200s__sh%u", intern_str(name), shared_gseq++);
            s = new_sym(name, SK_VAR, ty);
            s->is_static = 1;
            s->defined = 1;
            s->objsym = obj_add_sym(O, intern_cstr(nm), SEC_UNDEF, 0, 0);
            ptx_shared(s->objsym, type_complete(ty) ? type_size(ty) : 0, type_align(ty) < 16 ? 16 : type_align(ty),
                       storage == KW(KW_EXTERN) || !type_complete(ty));
            bind(s);
            if (tok.kind == T_ASSIGN)
                error_at(loc, "a shared variable cannot have an initializer");
        } else if (storage == KW(KW_TYPEDEF)) {
            s = lookup(name);
            if (s && s->level == level && s->kind == SK_TYPEDEF && type_compatible(s->ty, ty)) {
                /* harmless repetition */
            } else {
                if (s && s->level == level && !opt_cxx)
                    error_note(loc, s->loc, "the first declaration of it is here", s->kind == SK_TYPEDEF ?
                               "conflicting types for '%s'" : "'%s' redeclared as a different kind of symbol",
                               intern_str(name));
                if ((at.flags & AT_MAY_ALIAS) && ty->kind != TY_PTR && ty->kind != TY_FUNC)
                    ty = type_pun(ty);
                s = new_sym(name, SK_TYPEDEF, ty);
                bind(s);
                if ((at.flags & AT_TRANSPARENT) && type_is_record(ty))
                    (ty->canon ? ty->canon : ty)->transparent = 1;
                if (opt_cxx && type_is_record(ty) && ty->canon && !ty->canon->tag && !ty->canon->lname)
                    ty->canon->lname = name; /* typedef struct { } name: the name the type goes by in symbols */
            }
        } else if (ty->kind == TY_FUNC || file_scope || storage == KW(KW_EXTERN)) {
            Sym *cur;
            int bound = 0;
            if (inst_sym) {
                s = inst_sym; /* C++: this declaration is a template being read for one set of arguments */
                inst_sym = 0;
                bound = 1;
            } else if (targs_here) {
                s = spec_or_inst(name, ty, is_inline, loc);
                bound = 1;
            } else if (mem_here) {
                for (s = mem_here; s; s = s->over)
                    if (type_compatible(s->ty, ty))
                        break;
                if (!s)
                    error_at(loc, "the class declares no such '%s'", intern_str(name));
                bound = 1;
            } else {
                s = declare_global(name, ty, storage, loc);
            }
            if (opt_cxx && ty->kind == TY_FUNC) {
                if ((is_inline || is_cx) && s->objsym == NOSYM && !s->defined && !explicit_inst)
                    s->is_static = 1; /* an inline function is each unit's own */
                if (last_pdef) {
                    s->pdef = last_pdef;
                    s->npdef = last_npdef;
                }
                if (is_cx)
                    s->is_cx = 1;
            }
            if (!opt_cxx && is_cx && ty->kind == TY_FUNC) {
                /* a constexpr function (an extension: C23 has constexpr objects only): this unit's own */
                s->is_cx = 1;
                if (s->objsym == NOSYM && !s->defined)
                    s->is_static = 1;
            }
            sym_attrs(s, &at, is_inline, storage);
            if (ms_here && file_scope && tok.kind != T_LBRACE && !s->ms)
                ms_define(s, ty, loc);
            if (tls && ty->kind != TY_FUNC)
                s->is_tls = 1;
            cur = lookup(name);
            if (bound) {
                ;
            } else if (level == 0) {
                if (cur && cur != s &&
                    !(opt_cxx && ty->kind == TY_FUNC &&
                      (cur->kind == SK_TEMPLATE || (cur->kind == SK_VAR && cur->ty->kind == TY_FUNC))))
                    error_at(loc, "'%s' redeclared as a different kind of symbol", intern_str(name));
                if (!cur)
                    bind(s);
            } else if (!cur || cur->level != level || cur->real != s) {
                Sym *l = new_sym(name, SK_VAR, ty);
                l->real = s;
                bind(l);
            }
            if (ty->kind == TY_FUNC) {
                if (file_scope && (tok.kind == T_LBRACE || (ty->oldstyle && ty->nparams && is_declstart(&tok)))) {
                    if ((ms_here || s->ms) && tok.kind == T_LBRACE) {
                        /* its first parameter is [[mcc::static]]: kept, and made for each value it is called with */
                        ms_define(s, ty, loc);
                        return 1;
                    }
                    def_extern_inline = is_inline && storage == KW(KW_EXTERN) && !opt_cxx;
                    if (opt_cxx && s->is_cx && !s->body && tok.kind == T_LBRACE) {
                        /* a constexpr function is also kept as tokens, to be worked out where constants are wanted */
                        s->body = grab_balanced(&s->nbody);
                        replay(s->body, s->nbody);
                    }
                    if (mem_here) {
                        push_scope();
                        cs_bind(s->cls);
                        func_def(s, ty, loc);
                        pop_scope();
                        return 1;
                    }
                    func_def(s, ty, loc);
                    return 1;
                }
            } else if (tok.kind == T_ASSIGN) {
                if (s->defined)
                    error_at(loc, "redefinition of '%s'", intern_str(name));
                next();
                /* "extern int a[10]; int a[] = { 12, 34 };" defines all ten: the size of an earlier declaration holds
                   (tcc tests2 36_array_initialisers.c: a was two elements long and a[2] ... a[9] other objects) */
                if (!(ty->kind == TY_ARRAY && !ty->complete && s->ty->kind == TY_ARRAY && s->ty->complete))
                    s->ty = ty;
                cx_init_name = is_cx && !opt_cxx ? name : 0;
                static_init(s);
                cx_init_name = 0;
                if (is_cx)
                    cx_mark(sym_obj(s));
            } else if (storage != KW(KW_EXTERN) && !s->tentative && !s->defined && !(s->aflags & AT_REGISTER)) {
                s->tentative = 1;
                s->tent_next = tentatives;
                tentatives = s;
            }
        } else if (storage == KW(KW_STATIC)) {
            /* block scope static: an anonymous object */
            s = new_sym(name, SK_VAR, ty);
            s->is_static = 1;
            s->is_tls = (u8)tls;
            s->objsym = obj_add_sym(O, 0, SEC_UNDEF, 0, 0);
            sym_align(s->objsym, ty);
            bind(s);
            if (accept(T_ASSIGN)) {
                cx_init_name = is_cx && !opt_cxx ? name : 0;
                static_init(s);
                cx_init_name = 0;
                if (is_cx)
                    cx_mark(s->objsym);
            } else {
                if (!type_complete(ty))
                    error_at(loc, "variable has an incomplete type");
                define_data(s, 0);
            }
        } else {
            Sym *old = lookup(name);
            if (old && old->level == level && level > 0)
                error_at(loc, "redeclaration of '%s'", intern_str(name));
            if (tls)
                error_at(loc, "a thread-local object must be static or extern");
            s = new_sym(name, SK_VAR, ty);
            s->local = 1;
            if (vla) {
                /* the space is taken from the stack when the declaration is reached, and
                   stays until the function returns; the slot holds its address */
                u32 arg, vs;
                if (ty->vslot) {
                    arg = ir_load(F, IT_I64, M_64, ir_slot_addr(F, ty->vslot - 1, 0));
                } else {
                    arg = ir_ins(F, OP_MUL, IT_I64, vla, ir_const(F, IT_I64, type_size(ty->base)));
                    vs = ir_new_slot(F, 8, 8);
                    if (F->cur)
                        ir_store(F, M_64, ir_slot_addr(F, vs, 0), arg);
                    ty->vslot = vs + 1; /* for sizeof */
                }
                s->slot = ir_new_slot(F, 8, 8);
                s->byref = 1;
                if (F->cur && fn_nlabels && F == fn_func) {
                    /* a goto may lead back to before this declaration: the array's life ends there, and reaching the
                       declaration again starts from the stack as it was the first time (gcc.c-torture 20040811-1.c,
                       vla-dealloc-1.c: a million rounds of "lab:; int x[n]; ... goto lab;" ran out of stack). The
                       slot is 0 until the declaration has been reached once. */
                    u32 ds = ir_slot_addr(F, ir_new_slot(F, 8, 8), 0), zero = ir_const(F, IT_I64, 0), t, sp, st;
                    st = ir_raw(F, OP_STORE, IT_VOID, ds, zero);
                    F->ins[st].mem = M_64;
                    ir_append(F, fn_entry, st);
                    t = ir_load(F, IT_I64, M_64, ds);
                    sp = select64(t, t, ir_call(F, IT_I64, ir_const(F, IT_I64, 1), &zero, 1, 1, IF_ALLOCA));
                    ir_call(F, IT_VOID, ir_const(F, IT_I64, 2), &sp, 1, 1, IF_ALLOCA);
                    ir_store(F, M_64, ds, sp);
                }
                if (F->cur && level > 1 && ncleanup < 64) {
                    /* the first of a scope inside the function's own: the space lasts as long as the
                       scope, which matters when that is the body of a loop */
                    u32 k, zero = ir_const(F, IT_I64, 0);
                    for (k = ncleanup; k-- > 0;)
                        if (cleanups[k].level == level && !cleanups[k].fn)
                            break;
                    if (k == 0xffffffffU) {
                        cleanups[ncleanup].level = level;
                        cleanups[ncleanup].slot = ir_new_slot(F, 8, 8);
                        cleanups[ncleanup].fn = 0;
                        ir_store(F, M_64, ir_slot_addr(F, cleanups[ncleanup].slot, 0),
                                 ir_call(F, IT_I64, ir_const(F, IT_I64, 1), &zero, 1, 1, IF_ALLOCA));
                        ncleanup++;
                    }
                }
                if (F->cur)
                    ir_store(F, M_64, ir_slot_addr(F, s->slot, 0),
                             ir_call(F, IT_I64, ir_const(F, IT_I64, 0), &arg, 1, 1, IF_ALLOCA));
                bind(s);
                if (!accept(T_COMMA))
                    break;
                continue;
            }
            s->slot = ir_new_slot(F, type_complete(ty) ? type_size(ty) : 0, type_align(ty));
            sym_attrs(s, &at, 0, storage); /* register ... asm("x0") matters to inline assembly */
            bind(s); /* in scope from here on, its own initializer included */
            if (tok.kind == T_ASSIGN || (opt_cxx && tok.kind == T_LBRACE)) {
                Init in;
                u32 zero = 0;
                if (tok.kind == T_ASSIGN)
                    next();
                memset(&in, 0, sizeof in);
                in.slot = s->slot;
                in.try_static = const_table(ty) && tok.kind == T_LBRACE;
                if (ty->kind == TY_ARRAY || (type_is_record(ty) && tok.kind == T_LBRACE))
                    zero = emit_mem(OP_MEMZERO, ir_slot_addr(F, s->slot, 0), 0, type_size(ty), type_align(ty));
                initializer(&in, &s->ty);
                ty = s->ty;
                F->slots[s->slot].size = (u32)type_size(ty);
                if (zero)
                    F->ins[zero].c = (u32)type_size(ty);
                if (in.try_static && !in.nonconst && type_complete(ty) && !opt_no_const_tables) {
                    /* every element a constant: one object of the program's instead of the stack copy made at
                       each call (whose stores then have no reader and go) */
                    Sym *t = new_sym(name, SK_VAR, ty);
                    init_reserve(&in, type_size(ty));
                    t->is_static = 1;
                    t->objsym = obj_add_sym(O, 0, SEC_UNDEF, 0, 0);
                    sym_align(t->objsym, ty);
                    in.is_static = 1;
                    define_data(t, &in);
                    bind(t);
                }
                if (in.try_static)
                    buf_free(&in.buf);
            }
            else if (opt_cxx && tok.kind == T_LPAREN)
                paren_init(s, ty, loc);
            else if (opt_cxx && type_is_record(ty) && strncmp(cur_fn_name, "__ct_", 5) != 0 && ctor_set(ty)) {
                Expr ce, lv;
                ctor_call(&ce, ctor_set(ty), 0, 0, loc); /* the default constructor */
                set_expr(&lv, unqual(ty), ir_slot_addr(F, s->slot, 0), 1);
                assign(&lv, &ce);
            }
            if (!type_complete(ty))
                error_at(loc, "variable has an incomplete type");
        }
    next_d:
        if (!accept(T_COMMA))
            break;
    }
    expect(T_SEMI);
    return 0;
}

/* ---- statements ---- */

static Label *get_label(u32 name)
{
    Label *l;
    for (l = labels; l; l = l->next)
        if (l->name == name)
            return l;
    l = (Label *)arena_alloc(&A, sizeof(Label));
    l->name = name;
    l->blk = ir_new_block(fn_func); /* not F: a static initializer may be naming the label */
    l->loc = tok.loc;
    l->next = labels;
    labels = l;
    return l;
}

static u32 condition(void)
{
    Expr e;
    expect(T_LPAREN);
    expr(&e);
    rvalue(&e);
    expect(T_RPAREN);
    return to_bool(&e);
}

static int case_uns; /* the cases being sorted are of an unsigned type */

static int case_cmp(const void *a, const void *b)
{
    i64 x = ((const Case *)a)->val, y = ((const Case *)b)->val;
    if (case_uns)
        return (u64)x < (u64)y ? -1 : (u64)x > (u64)y;
    return x < y ? -1 : x > y;
}

/* Binary search over the sorted cases [lo, hi). */
static void switch_dispatch(u32 v, int it, int uns, Case *c, u32 lo, u32 hi, u32 dflt)
{
    u32 k, nb, mid, lb, rb;
    if (hi - lo <= 3) {
        for (k = lo; k < hi; k++) {
            nb = ir_new_block(F);
            if (c[k].hi == c[k].val)
                ir_br(F, ir_ins(F, OP_EQ, IT_I32, v, ir_const(F, it, (u64)c[k].val)), c[k].blk, nb);
            else
                {
                    u32 sq78_ = ir_const(F, it, (u64)c[k].hi - (u64)c[k].val);
                    u32 sq79_ = ir_ins(F, OP_SUB, it, v, ir_const(F, it, (u64)c[k].val));
                    ir_br(F, ir_ins(F, OP_ULE, IT_I32, sq79_, sq78_), c[k].blk, nb);
                }
            F->cur = nb;
        }
        ir_jmp(F, dflt);
        return;
    }
    mid = lo + (hi - lo) / 2;
    lb = ir_new_block(F);
    rb = ir_new_block(F);
    ir_br(F, ir_ins(F, uns ? OP_ULT : OP_SLT, IT_I32, v, ir_const(F, it, (u64)c[mid].val)), lb, rb);
    F->cur = lb;
    switch_dispatch(v, it, uns, c, lo, mid, dflt);
    F->cur = rb;
    switch_dispatch(v, it, uns, c, mid, hi, dflt);
}

AsmStmt *asm_stmts;
static u32 nasm_stmts, cap_asm_stmts;

/* the number of the general register called s ("x3", "w3", "r3", "lr"), or -1 */
static int asm_reg(const char *s)
{
    int n;
    if (strcmp(s, "lr") == 0)
        return 30;
    if (strcmp(s, "fp") == 0)
        return 29;
    if ((s[0] != 'x' && s[0] != 'w' && s[0] != 'r') || s[1] < '0' || s[1] > '9')
        return -1;
    n = s[1] - '0';
    if (s[2] >= '0' && s[2] <= '9' && !s[3])
        n = n * 10 + (s[2] - '0');
    else if (s[2])
        return -1;
    return n <= 30 ? n : -1;
}

/* x86-64: the number of the register called s ("rax", "%eax", "r10", "xmm3": 32 and up), or -1 */
static int x64_asm_reg(const char *s)
{
    static const char *const names[4][8] = {
        { "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi" },
        { "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi" },
        { "ax", "cx", "dx", "bx", "sp", "bp", "si", "di" },
        { "al", "cl", "dl", "bl", "spl", "bpl", "sil", "dil" }
    };
    int k, j, n;
    if (*s == '%')
        s++;
    for (k = 0; k < 4; k++)
        for (j = 0; j < 8; j++)
            if (strcmp(s, names[k][j]) == 0)
                return j;
    if (s[0] == 'r' && s[1] >= '0' && s[1] <= '9') {
        n = s[1] - '0';
        k = 2;
        if (s[2] >= '0' && s[2] <= '9')
            n = n * 10 + (s[k++] - '0');
        if (s[k] == 'd' || s[k] == 'w' || s[k] == 'b')
            k++;
        return !s[k] && n >= 8 && n <= 15 ? n : -1;
    }
    if (strncmp(s, "xmm", 3) == 0 && s[3] >= '0' && s[3] <= '9') {
        n = s[3] - '0';
        if (s[4] >= '0' && s[4] <= '9' && !s[5])
            n = n * 10 + (s[4] - '0');
        else if (s[4])
            return -1;
        return n <= 15 ? 32 + n : -1;
    }
    return -1;
}

/* x86-64: what the constraint cs asks for: 'r' (o->reg when it names one register), 'm' or 'i' */
static int x64_asm_constraint(const char *cs, AsmOp *o)
{
    const char *q;
    int kind = 'i';
    if ((q = strstr(cs, "@cc")) != 0) { /* "=@ccnz": the condition, 0 or 1, as the template leaves the flags */
        char *t = (char *)xmalloc(strlen(q + 3) + 1);
        strcpy(t, q + 3);
        o->text = t;
        return 'r';
    }
    for (q = cs; *q; q++) {
        const char *one = strchr("acdb..SD", *q);
        if (*q >= '0' && *q <= '9') {
            o->tied = (signed char)(*q - '0');
            return 'r';
        }
        if (*q != '.' && one && *one) {
            if (o->reg < 0)
                o->reg = (signed char)(one - "acdb..SD");
            return 'r';
        }
        if (*q == 'r' || *q == 'q' || *q == 'Q' || *q == 'R' || *q == 'l' || *q == 'p' || *q == 'g')
            return 'r';
        if (*q == 'm' || *q == 'o' || *q == 'V')
            kind = 'm';
    }
    return kind;
}

/* asm [qualifiers] ( "template" [: outputs [: inputs [: clobbers [: labels]]]] )
   The current token follows "asm". Inside a function it becomes a call
   (IF_ASM) whose arguments are the values the template reads, followed by
   one OP_ASMOUT for each register it writes. */
#define ASM_MAXOPS 64 /* (gcc allows 30; tcgen05.ld .x32 reads 32 registers and its address) */
static void asm_statement(int top)
{
    Buf b, c;
    Expr e, outs[ASM_MAXOPS];
    AsmOp ops[ASM_MAXOPS];
    AsmStmt *st;
    u32 args[ASM_MAXOPS], nargs = 0, nops = 0, loc = tok.loc, k, call;
    u64 clobbers = 0;
    int part = 0;

    int vol = 0, memclob = 0;
    while (tok.kind == KW(KW_VOLATILE) || tok.kind == KW(KW_INLINE) || tok.kind == KW(KW_GOTO)) {
        vol |= tok.kind != KW(KW_INLINE);
        next();
    }
    expect(T_LPAREN);
    memset(&b, 0, sizeof b);
    if (tok.kind != T_STR)
        error_at(tok.loc, "expected the assembler text");
    string_literal(&b);
    for (;;) {
        if (tok.kind == T_SCOPE)
            tok.kind = T_COLON; /* C++ read "::": the other colon is still to come */
        else if (!accept(T_COLON))
            break;
        part++;
        while (tok.kind != T_COLON && tok.kind != T_SCOPE && tok.kind != T_RPAREN) {
            if (part == 3) {
                int r;
                if (tok.kind != T_STR)
                    error_at(tok.loc, "expected the name of a clobbered register");
                memset(&c, 0, sizeof c);
                string_literal(&c);
                memclob |= !strcmp((char *)c.p, "memory");
                r = opt_arch == ARCH_X64 ? x64_asm_reg((char *)c.p) : asm_reg((char *)c.p);
                if (r >= 0)
                    clobbers |= (u64)1 << r;
                buf_free(&c);
            } else if (part > 3) {
                error_at(tok.loc, "asm goto is not supported");
            } else {
                AsmOp *o;
                const char *q;
                char *cs;
                u64 cv;
                if (nops == ASM_MAXOPS)
                    error_at(tok.loc, "too many asm operands");
                o = &ops[nops];
                memset(o, 0, sizeof *o);
                o->reg = o->tied = -1;
                if (accept(T_LBRACK)) {
                    o->name = tok.v;
                    next();
                    expect(T_RBRACK);
                }
                if (tok.kind != T_STR)
                    error_at(tok.loc, "expected an operand constraint");
                memset(&c, 0, sizeof c);
                string_literal(&c);
                cs = (char *)c.p;
                expect(T_LPAREN);
                if (tok.kind == T_IDENT && peek()->kind == T_RPAREN) {
                    Sym *s = lookup(tok.v);
                    if (s && s->kind == SK_VAR && (s->aflags & AT_REGISTER) && s->asmname)
                        o->reg = (signed char)(opt_arch == ARCH_X64 ? x64_asm_reg(intern_str(s->asmname)) : asm_reg(intern_str(s->asmname)));
                }
                expr(&e);
                expect(T_RPAREN);
                o->out = part == 1 ? (strchr(cs, '+') ? 2 : 1) : 0;
                o->kind = 'i';
                if (opt_arch == ARCH_X64 && !cur_fn_dev) {
                    o->kind = (u8)x64_asm_constraint(cs, o);
                    o->cls = (u8)(type_is_scalar(e.ty) && type_complete(e.ty) ? type_size(e.ty) : 8); /* its size */
                } else
                for (q = cs; *q; q++) {
                    if (*q >= '0' && *q <= '9') {
                        o->tied = (signed char)(*q - '0');
                        o->kind = 'r';
                        break;
                    }
                    if (*q == 'r' || *q == 'p' || (cur_fn_dev && (*q == 'l' || *q == 'f' || *q == 'd' || *q == 'h'))) {
                        o->kind = 'r';
                        o->cls = (u8)*q;
                        break;
                    }
                    if (*q == 'Q' || *q == 'm' || *q == 'o' || *q == 'U')
                        o->kind = 'm';
                }
                buf_free(&c);
                if (o->kind == 'm') {
                    if (!e.lval || e.bitwidth)
                        error_at(loc, "asm operand must be in memory");
                    args[nargs++] = e.v;
                } else if (part == 1) {
                    need_lvalue(&e);
                    if (o->kind != 'r' || !type_is_scalar(e.ty) || (type_is_float(e.ty) && !cur_fn_dev) || type_is_128(e.ty))
                        error_at(loc, "unsupported asm output operand");
                    outs[nops] = e;
                    o->ty = (u8)type_ir(e.ty);
                    if (o->out == 2) {
                        rvalue(&e);
                        args[nargs++] = e.v;
                    }
                } else {
                    rvalue(&e);
                    if (!type_is_scalar(e.ty) || (type_is_float(e.ty) && !cur_fn_dev) || type_is_128(e.ty))
                        error_at(loc, "unsupported asm input operand");
                    if (o->kind == 'r') {
                        o->ty = (u8)type_ir(e.ty);
                        args[nargs++] = e.v;
                    } else if (F->cur || top) {
                        char num[320];
                        Ins *vi = &F->ins[e.v];
                        if (ir_is_const(F, e.v, &cv)) {
                            sprintf(num, "%ld", (long)(type_ir(e.ty) == IT_I32 ? (i64)(i32)cv : (i64)cv));
                        } else if (vi->op == OP_ADDR) {
                            const char *sn;
                            if (!O->syms[vi->a].name) {
                                sprintf(num, ".Lmcc.%u", vi->a);
                                obj_bind_name(O, vi->a, intern_cstr(num));
                            }
                            sn = intern_str(O->syms[vi->a].name);
                            if (strlen(sn) > 280)
                                error_at(loc, "symbol name too long for an asm operand");
                            sprintf(num, "%s%+ld", sn, (long)(i32)vi->b);
                        } else {
                            error_at(loc, "asm operand is not a constant");
                        }
                        cs = (char *)xmalloc(strlen(num) + 1);
                        strcpy(cs, num);
                        o->text = cs;
                    }
                }
                nops++;
            }
            if (!accept(T_COMMA))
                break;
        }
    }
    expect(T_RPAREN);
    if (opt_syntax_only || opt_skip_asm || (opt_target != TARGET_LINUX && !cur_fn_dev)) {
        if (!opt_syntax_only && !opt_skip_asm)
            error_at(loc, "inline assembly is only supported for Linux targets");
        buf_free(&b);
        return;
    }
    if (top) {
        const char *file;
        u32 line, col;
        if (nops)
            error_at(loc, "asm outside a function takes no operands");
        loc_decode(loc, &file, &line, &col);
        if (opt_asm_text) {
            buf_put(opt_asm_text, b.p, strlen((char *)b.p));
            buf_u8(opt_asm_text, '\n');
        } else {
            gas_text((char *)b.p, strlen((char *)b.p), SEC_TEXT, file, line, 1);
        }
        unit_asm = 1;
        buf_free(&b);
        return;
    }
    if (!F->cur) {
        buf_free(&b);
        return;
    }
    if (nasm_stmts == cap_asm_stmts) {
        cap_asm_stmts = cap_asm_stmts ? cap_asm_stmts * 2 : 64;
        asm_stmts = (AsmStmt *)xrealloc(asm_stmts, cap_asm_stmts * sizeof(AsmStmt));
    }
    st = &asm_stmts[nasm_stmts];
    st->tmpl = (char *)b.p;
    st->nops = nops;
    st->ops = (AsmOp *)xmalloc((nops + 1) * sizeof(AsmOp));
    memcpy(st->ops, ops, nops * sizeof(AsmOp));
    st->clobbers = clobbers;
    st->loc = loc;
    st->dev = (u8)(cur_fn_dev != 0);
    /* (a matrix product nothing reads - a GEMM tile's rows past the matrix's end, their stores decided away - goes, as
       ptxas drops it: papyrus' GEMM of one row kept 32 mma.sync for ptxas's 4. MCC_NOASMDCE) */
    st->pure = 0;
    if (st->dev && !vol && !memclob && !getenv("MCC_NOASMDCE")) {
        for (k = 0; k < nops && ops[k].kind != 'm'; k++)
            ;
        if (k == nops)
            for (k = 0; k < nops; k++)
                if (ops[k].out)
                    st->pure = 1;
    }
    call = ir_call(F, IT_VOID, ir_const(F, IT_I64, nasm_stmts++), args, nargs, nargs, IF_ASM);
    for (k = 0; k < nops; k++)
        if (ops[k].kind == 'r' && ops[k].out) {
            Expr val;
            u32 v = ir_raw(F, OP_ASMOUT, ops[k].ty, call, k);
            ir_append(F, F->cur, v);
            set_expr(&val, outs[k].ty, v, 0);
            store_expr(&outs[k], &val);
        }
}

/* ---- #pragma unroll ---- */

/* Whether the n tokens at t are an expression that reading twice does no harm: no calls, nothing assigned. */
static int unroll_pure(const Token *t, u32 n)
{
    u32 k;
    for (k = 0; k < n; k++) {
        int kd = t[k].kind;
        if (kd == T_INC || kd == T_DEC || (kd >= T_ASSIGN && kd <= T_OREQ) || kd == T_LBRACE || kd == T_COMMA)
            return 0;
        if (kd == T_LPAREN && k && (t[k - 1].kind == T_IDENT || t[k - 1].kind == T_RPAREN || t[k - 1].kind == T_RBRACK || t[k - 1].kind == T_GT))
            return 0;
    }
    return 1;
}

/* v as a value of the integer type ty. */
static i64 unroll_fit(Type *ty, i64 v)
{
    u32 bits = (u32)type_size(ty) * 8;
    if (bits >= 64)
        return v;
    if (type_is_unsigned(ty))
        return (i64)((u64)v & (((u64)1 << bits) - 1));
    return (i64)((u64)v << (64 - bits)) >> (64 - bits);
}

/* The value of the n tokens at t (the last a semicolon) if they are a constant, with the counter s as it is. */
static int unroll_const(const Token *t, u32 n, i64 *val)
{
    Expr e;
    u64 c = 0;
    if (n < 2 || !unroll_pure(t, n - 1))
        return 0;
    replay(t, n);
    assign_expr(&e);
    rvalue(&e);
    if (tok.kind != T_SEMI)
        error_at(tok.loc, "expected ';'");
    next();
    if (!type_is_int(e.ty) || !ir_is_const(F, e.v, &c))
        return 0;
    *val = type_is_unsigned(e.ty) ? (i64)c : unroll_fit(e.ty, (i64)c);
    return 1;
}

/* The variable that the first part of a for statement (its n tokens at t, through the semicolon) sets to a
   constant and nothing else, and that constant: the loop's counter. 0 if it is not of that form. */
static Sym *unroll_var(const Token *t, u32 n, i64 *val)
{
    u32 k, depth = 0, eq = 0;
    Sym *s;
    for (k = 0; k + 1 < n; k++) {
        int kd = t[k].kind;
        if (kd == T_LPAREN || kd == T_LBRACK || kd == T_LBRACE)
            depth++;
        else if (kd == T_RPAREN || kd == T_RBRACK || kd == T_RBRACE)
            depth--;
        else if (depth == 0 && kd == T_COMMA)
            return 0;
        else if (depth == 0 && kd == T_ASSIGN && !eq)
            eq = k;
    }
    if (!eq || t[eq - 1].kind != T_IDENT || (eq > 1 && (t[eq - 2].kind == T_DOT || t[eq - 2].kind == T_ARROW)))
        return 0; /* (a field, "p->n = 0", is not the variable n: that one was set to the loop's first value) */
    s = lookup(t[eq - 1].v);
    if (!s || s->kind != SK_VAR || !s->local || s->cv || s->byref || s->real || !type_is_int(s->ty) || type_size(s->ty) > 8)
        return 0;
    if (!unroll_const(t + eq + 1, n - eq - 1, val))
        return 0;
    return s;
}

/* Device code: a counter that starts at the thread's number in its block, for (int i = threadIdx.x; i < N; i += S) with N
   and S constants (a block's threads staging a tile into shared memory): the counter starts somewhere in 0..1023, so the
   loop runs at most as often as it does from 0, and that bound K is known. Such a loop becomes K guarded copies of its
   body (each: the test, the body, the step; a failed test leaves), as nvcc's front end unrolls it: the copies' loads are
   in flight together instead of one round trip per iteration (ufsm's gemm_ns_k tile loads: 1.9x nvcc's time on sm_86).
   n tokens at t, the declaration; returns the counter (and *val = 0, the least start) or 0. MCC_NOTIDU: off. */
static int opt_notidu = -1;
static u32 id_threadidx, id_dimx, id_dimy, id_dimz;
static Sym *unroll_var_tid(const Token *t, u32 n, i64 *val)
{
    u32 k = 0, eq = 0;
    Sym *s;
    if (opt_notidu < 0)
        opt_notidu = getenv("MCC_NOTIDU") != 0;
    if (opt_notidu || !cur_fn_dev)
        return 0;
    if (!id_threadidx) {
        id_threadidx = intern_cstr("threadIdx");
        id_dimx = intern_cstr("x");
        id_dimy = intern_cstr("y");
        id_dimz = intern_cstr("z");
    }
    for (k = 0; k + 1 < n; k++)
        if (t[k].kind == T_ASSIGN) {
            eq = k;
            break;
        }
    if (!eq || t[eq - 1].kind != T_IDENT || (eq > 1 && (t[eq - 2].kind == T_DOT || t[eq - 2].kind == T_ARROW)))
        return 0; /* (a field, "p->n = 0", is not the variable n: that one was set to the loop's first value) */
    k = eq + 1;
    /* (int) / (unsigned) / (unsigned int) threadIdx.x */
    if (k + 2 < n && t[k].kind == T_LPAREN) {
        u32 j = k + 1;
        while (j < n && (t[j].kind == KW(KW_INT) || t[j].kind == KW(KW_UNSIGNED)))
            j++;
        if (j == k + 1 || j >= n || t[j].kind != T_RPAREN)
            return 0;
        k = j + 1;
    }
    if (k + 3 > n || t[k].kind != T_IDENT || t[k].v != id_threadidx || t[k + 1].kind != T_DOT || t[k + 2].kind != T_IDENT ||
        (t[k + 2].v != id_dimx && t[k + 2].v != id_dimy && t[k + 2].v != id_dimz))
        return 0;
    if (k + 3 < n && t[k + 3].kind != T_SEMI)
        return 0;
    s = lookup(t[eq - 1].v);
    if (!s || s->kind != SK_VAR || !s->local || s->cv || s->byref || s->real || !type_is_int(s->ty) || type_size(s->ty) < 4 ||
        type_size(s->ty) > 8)
        return 0;
    *val = 0;
    return s;
}

/* The condition of such a loop, n tokens at t (the last a semicolon), is s < e or s <= e, e not mentioning s: true for a
   start of 0 at least as often as for any larger one. */
static int unroll_tid_cond(Sym *s, const Token *t, u32 n)
{
    u32 k;
    if (n < 4 || t[0].kind != T_IDENT || t[0].v != s->name || (t[1].kind != T_LT && t[1].kind != T_LE))
        return 0;
    for (k = 2; k < n; k++)
        if ((t[k].kind == T_IDENT && t[k].v == s->name) || t[k].kind == T_COMMA || t[k].kind == T_QUESTION ||
            t[k].kind == T_ANDAND || t[k].kind == T_OROR)
            return 0;
    return 1;
}

/* The step of the loop, n tokens at t (the last a semicolon), is one that is understood: s++, ++s, s--, --s,
   s += c, s -= c, s *= c, s <<= c, s >>= c or s = c, for a c that is constant given s. With val, *val is the
   counter and becomes what the step makes of it. */
/* A loop body that can be read more than once without asking for it: no labels, no static objects. */
static int unroll_plain(const Token *t, u32 n)
{
    u32 k, depth = 0, sw = 0, swd[8];
    int pend = 0; /* (a switch whose brace is still to come) */
    for (k = 0; k < n; k++) {
        int kd = t[k].kind;
        /* (case and default inside a switch that the body holds whole are that switch's) */
        if (kd == KW(KW_SWITCH))
            pend = 1;
        else if (kd == T_LBRACE) {
            depth++;
            if (pend && sw < 8)
                swd[sw++] = depth;
            pend = 0;
        } else if (kd == T_RBRACE) {
            if (sw && swd[sw - 1] == depth)
                sw--;
            depth--;
        }
        if (kd == KW(KW_GOTO) || kd == KW(KW_STATIC) || ((kd == KW(KW_CASE) || kd == KW(KW_DEFAULT)) && !sw))
            return 0;
        if (kd == T_IDENT && k + 1 < n && t[k + 1].kind == T_COLON &&
            (k == 0 || t[k - 1].kind == T_SEMI || t[k - 1].kind == T_LBRACE || t[k - 1].kind == T_RBRACE || t[k - 1].kind == T_RPAREN))
            return 0;
    }
    return 1;
}

/* No branch of its own in the body (if, continue, break, return; a ?: is a select): its copies, the counter a constant in
   each, are one straight run of code. A branchy one (ufsm's chamfer reference: 13 neighbours each tested for the box) became
   13 sets of tests computed up front, spilled (+26 % instructions); a straight one gives its small arrays to registers. */
static int unroll_straight(const Token *t, u32 n)
{
    u32 k;
    for (k = 0; k < n; k++) {
        int kd = t[k].kind;
        if (kd == KW(KW_IF) || kd == KW(KW_CONTINUE) || kd == KW(KW_BREAK) || kd == KW(KW_RETURN) || kd == KW(KW_SWITCH) ||
            kd == KW(KW_WHILE) || kd == KW(KW_DO))
            return 0;
    }
    return 1;
}

static int unroll_quiet; /* a step that is not a constant is no error: the loop was not asked to be unrolled */

static int unroll_step(Sym *s, const Token *t, u32 n, i64 *val)
{
    i64 c = 0, v = val ? *val : 0;
    int op;
    if (n == 3 && ((t[0].kind == T_IDENT && t[0].v == s->name && (t[1].kind == T_INC || t[1].kind == T_DEC)) ||
                   (t[1].kind == T_IDENT && t[1].v == s->name && (t[0].kind == T_INC || t[0].kind == T_DEC)))) {
        op = t[0].kind == T_IDENT ? t[1].kind : t[0].kind;
        if (val)
            *val = op == T_INC ? v + 1 : v - 1;
        return 1;
    }
    if (n < 4 || t[0].kind != T_IDENT || t[0].v != s->name)
        return 0;
    op = t[1].kind;
    if (op != T_ASSIGN && op != T_ADDEQ && op != T_SUBEQ && op != T_MULEQ && op != T_SHLEQ && op != T_SHREQ)
        return 0;
    if (!unroll_pure(t + 2, n - 3))
        return 0;
    if (!val)
        return 1;
    if (!unroll_const(t + 2, n - 2, &c)) {
        if (unroll_quiet)
            return 0;
        error_at(t[0].loc, "#pragma unroll: the step of the loop is not a constant");
    }
    switch (op) {
    case T_ASSIGN: v = c; break;
    case T_ADDEQ: v = (i64)((u64)v + (u64)c); break;
    case T_SUBEQ: v = (i64)((u64)v - (u64)c); break;
    case T_MULEQ: v = (i64)((u64)v * (u64)c); break;
    case T_SHLEQ: v = (i64)((u64)v << (c & 63)); break;
    default: v = type_is_unsigned(s->ty) ? (i64)((u64)v >> (c & 63)) : v >> (c & 63); break;
    }
    *val = v;
    return 1;
}

/* Whether the n tokens at t may change the variable called name. */
static int unroll_writes(u32 name, const Token *t, u32 n)
{
    u32 k;
    for (k = 0; k < n; k++) {
        if (t[k].kind != T_IDENT || t[k].v != name)
            continue;
        if (k && (t[k - 1].kind == T_INC || t[k - 1].kind == T_DEC))
            return 1;
        /* &name: its address taken (dropbear's for (n = 32; n <= MAX; n *= 2) getgrouplist(.., &n) unrolled to &32); a
           binary & follows an operand */
        if (k && t[k - 1].kind == T_AMP &&
            (k == 1 || (t[k - 2].kind != T_IDENT && t[k - 2].kind != T_NUM && t[k - 2].kind != T_CHAR && t[k - 2].kind != T_STR &&
                        t[k - 2].kind != T_RPAREN && t[k - 2].kind != T_RBRACK && t[k - 2].kind != T_INC && t[k - 2].kind != T_DEC)))
            return 1;
        if (k + 1 < n && (t[k + 1].kind == T_INC || t[k + 1].kind == T_DEC || (t[k + 1].kind >= T_ASSIGN && t[k + 1].kind <= T_OREQ)))
            return 1;
    }
    return 0;
}

/* The tokens that were passed while grabbing, and one more if extra is given. */
static Token *grab_done(u32 *np, const Token *extra)
{
    u32 n = ngrab + (extra ? 1 : 0);
    Token *out = (Token *)arena_alloc(&A, (n ? n : 1) * sizeof(Token));
    grabbing = 0;
    memcpy(out, grabbed, ngrab * sizeof(Token));
    if (extra)
        out[ngrab] = *extra;
    *np = n;
    return out;
}

/* Passes the tokens up to one of kind end outside all brackets, which stays the current one. */
static void grab_to(int end)
{
    u32 depth = 0;
    ngrab = 0;
    grabbing = 1;
    for (;;) {
        int k = tok.kind;
        if (k == T_EOF)
            error_at(tok.loc, "unexpected end of file");
        if (k == end && depth == 0)
            return;
        if (k == T_LPAREN || k == T_LBRACK || k == T_LBRACE)
            depth++;
        else if (k == T_RPAREN || k == T_RBRACK || k == T_RBRACE)
            depth--;
        next();
    }
}

static void statement1(void);

/* C99: an if, a switch, a while and a do statement are blocks (as a for statement is): a tag or an enumeration
   constant declared in the condition, "if (sizeof(struct s { int a; }))", ends with the statement. */
static void statement(void)
{
    int k = tok.kind;
    if (opt_c99 && !opt_cxx && (k == KW(KW_IF) || k == KW(KW_SWITCH) || k == KW(KW_WHILE) || k == KW(KW_DO))) {
        push_scope();
        statement1();
        pop_scope();
    } else {
        statement1();
    }
}

/* (and so is each statement they govern: "if (x) c = sizeof(struct foo { int a; });") */
static void substatement(void)
{
    if (opt_c99 && !opt_cxx && tok.kind != T_LBRACE) {
        push_scope();
        statement();
        pop_scope();
    } else {
        statement();
    }
}

static void statement1(void)
{
    u32 saved_break = break_blk, saved_cont = cont_blk, saved_bl = break_level, saved_cl = cont_level;
    u32 loc = tok.loc;
    int want = sv_pending;
    Expr e;

    sv_pending = 0;
    if (tok.kind == T_IDENT && id_mcc_unroll && tok.v == id_mcc_unroll) {
        /* #pragma unroll [n] */
        i64 n = 0;
        next();
        if (tok.kind != KW(KW_FOR) && tok.kind != KW(KW_WHILE) && tok.kind != KW(KW_DO))
            n = const_int_expr();
        if (tok.kind == KW(KW_FOR))
            unroll_req = n > 0 && n < 65536 ? (u32)n : 65536;
        statement();
        unroll_req = 0;
        return;
    }
    switch (tok.kind) {
    case T_LBRACE:
        next();
        compound(1);
        return;
    case T_SEMI:
        next();
        return;
    case KW(KW_ASM):
        next();
        asm_statement(0);
        expect(T_SEMI);
        return;
    case KW(KW_LABEL):
        next();
        for (;;) {
            Label *l;
            if (tok.kind != T_IDENT)
                error_at(tok.loc, "expected a label name");
            l = (Label *)arena_alloc(&A, sizeof(Label));
            l->name = tok.v;
            l->blk = ir_new_block(F);
            l->loc = tok.loc;
            l->local = level;
            l->defined = 0;
            l->next = labels;
            labels = l;
            next();
            if (!accept(T_COMMA))
                break;
        }
        expect(T_SEMI);
        sv_pending = want;
        return;
    case KW(KW_ATTRIBUTE): {
        Attr sa; /* __attribute__((fallthrough)); */
        attributes(&sa);
        expect(T_SEMI);
        return;
    }
    case KW(KW_IF): {
        u32 c, tb, eb, end;
        next();
        if (opt_cxx && tok.kind == T_IDENT && tok.v == id_constexpr) {
            /* only the branch that is taken is read as code */
            i64 on;
            next();
            expect(T_LPAREN);
            on = const_int_expr();
            expect(T_RPAREN);
            if (on)
                statement();
            else
                skip_statement();
            if (accept(KW(KW_ELSE))) {
                if (on)
                    skip_statement();
                else
                    statement();
            }
            return;
        }
        if (opt_cxx && tok.kind == T_LPAREN && is_declstart(peek())) {
            /* if (type name = value): the variable lives as long as the statement */
            u32 nd, k, depth = 0;
            Token *d = grab_balanced(&nd);
            int is_decl = 0;
            for (k = 0; k < nd; k++) {
                if (d[k].kind == T_LPAREN || d[k].kind == T_LBRACK || d[k].kind == T_LBRACE)
                    depth++;
                else if (d[k].kind == T_RPAREN || d[k].kind == T_RBRACK || d[k].kind == T_RBRACE)
                    depth--;
                else if (d[k].kind == T_ASSIGN && depth == 1)
                    is_decl = 1;
            }
            if (is_decl) {
                Token again[4];
                d[nd - 1].kind = T_SEMI;
                push_scope();
                replay(d + 1, nd - 1);
                declaration(0);
                memset(again, 0, sizeof again);
                again[0].kind = KW(KW_IF);
                again[1].kind = T_LPAREN;
                again[2].kind = T_IDENT;
                again[2].v = scopes[level].syms->name;
                again[3].kind = T_RPAREN;
                again[0].loc = again[1].loc = again[2].loc = again[3].loc = loc;
                replay(again, 4);
                statement();
                pop_scope();
                return;
            }
            replay(d, nd);
        }
        c = condition();
        if (inl.on && inl.cx) {
            u64 cv = 0;
            if (ir_is_const(F, c, &cv)) {
                if (cv)
                    statement();
                else
                    skip_statement();
                if (accept(KW(KW_ELSE))) {
                    if (cv)
                        skip_statement();
                    else
                        statement();
                }
                return;
            }
        }
        tb = ir_new_block(F);
        eb = ir_new_block(F);
        ir_br(F, c, tb, eb);
        F->cur = tb;
        substatement();
        if (accept(KW(KW_ELSE))) {
            end = ir_new_block(F);
            ir_jmp(F, end);
            F->cur = eb;
            substatement();
            ir_jmp(F, end);
            F->cur = end;
        } else {
            ir_jmp(F, eb);
            F->cur = eb;
        }
        return;
    }
    case KW(KW_WHILE): {
        /* if (cond) do body while (cond); */
        u32 latch = ir_new_block(F), body = ir_new_block(F), end = ir_new_block(F), n, depth = 0;
        Token *ct;
        next();
        if (opt_size) {
            /* one copy of the test: enter at the bottom. The condition is
               still read here, as unreachable code, to record its tokens. */
            ir_jmp(F, latch);
            F->cur = 0;
        }
        rec_start();
        ir_br(F, condition(), body, end);
        for (n = 0; n < nrec; n++) {
            if (rec[n].kind == T_LPAREN)
                depth++;
            else if (rec[n].kind == T_RPAREN && --depth == 0)
                break;
        }
        n++;
        ct = rec_stop(n);
        F->cur = body;
        F->blk[body].lhdr = 1;
        break_blk = end;
        break_level = level;
        cont_blk = latch;
        cont_level = level;
        substatement();
        ir_jmp(F, latch);
        F->cur = latch;
        replay(ct, n);
        ir_br(F, condition(), body, end);
        F->cur = end;
        break;
    }
    case KW(KW_DO): {
        u32 body = ir_new_block(F), cond = ir_new_block(F), end = ir_new_block(F);
        next();
        ir_jmp(F, body);
        F->cur = body;
        break_blk = end;
        break_level = level;
        cont_blk = cond;
        cont_level = level;
        substatement();
        ir_jmp(F, cond);
        F->cur = cond;
        if (!accept(KW(KW_WHILE)))
            error_at(tok.loc, "expected 'while'");
        ir_br(F, condition(), body, end);
        expect(T_SEMI);
        F->cur = end;
        break;
    }
    case KW(KW_FOR): {
        /* the condition guards the loop and is tested again after each step */
        u32 ur = unroll_req > 1 && !opt_nounroll ? unroll_req : 0;
        int once = unroll_req == 1; /* #pragma unroll 1 */
        int asked = unroll_req > 1 && !opt_nounroll && cur_fn_dev; /* device code: an unroll asked for and not done is said */
        u32 an0 = auto_n;
        int tidu = 0;               /* the counter starts at threadIdx (unroll_var_tid): guarded copies */
        u8 tidg[UNROLL_TID_N] = {1, 1, 1, 1, 1, 1, 1, 1}; /* (which of them need their test) */
        /* device code: a short loop that counts to a constant is unrolled unasked, as nvcc does */
        int au = !ur && !unroll_req && (cur_fn_dev || opt_level >= 3) && !opt_nounroll && !opt_size && !opt_noauto && au_n++ < opt_aumax;
        u32 for_loc = tok.loc;
        u32 body = ur || au ? 0 : ir_new_block(F), step = ur || au ? 0 : ir_new_block(F), end = ur || au ? 0 : ir_new_block(F), n = 0, depth = 0, test = 0;
        Token *ct = 0;
        Sym *uv = 0;
        i64 uval = 0;
        unroll_req = 0;
        if (opt_nopunroll < 0) {
            opt_nopunroll = getenv("MCC_NOPUNROLL") != 0;
            opt_nogload = getenv("MCC_NOGLOAD") != 0;
            opt_notidpu = getenv("MCC_NOTIDPU") != 0;
            opt_punroll = getenv("MCC_PUNROLL") ? (u32)atoi(getenv("MCC_PUNROLL")) : 0;
        }
        next();
        expect(T_LPAREN);
        push_scope();
        if (au && opt_autolog)
            warn_at(for_loc, "loop %u looked at", au_n);
        if (ur || au) {
            ngrab = 0;
            grabbing = 1;
        }
        if (is_declstart(&tok)) {
            declaration(0);
        } else {
            if (tok.kind != T_SEMI)
                expr(&e);
            expect(T_SEMI);
        }
        if (ur || au) {
            u32 in;
            Token *itk = grab_done(&in, 0);
            uv = unroll_var(itk, in, &uval);
            if (!uv && (au || (ur && cur_fn_dev && !opt_size && !opt_noauto))) {
                uv = unroll_var_tid(itk, in, &uval);
                tidu = uv != 0;
                if (tidu && ur) {
                    /* #pragma unroll before a loop from threadIdx (ultra's mm_k: "for (e = threadIdx.x; e < 1024; e += 256)",
                       its tile's loads): the counter is no constant, so the asked-for way has nothing to read the
                       condition with and left an ordinary loop, where the same loop without the pragma got its copies.
                       It is unrolled the unasked way. */
                    ur = 0;
                    au = 1;
                }
            }
            if (au && opt_autolog && !uv)
                warn_at(for_loc, "loop %u: no counter", au_n);
        }
        if (uv && tok.kind != T_SEMI) {
            /* #pragma unroll: the body and the step are read once for each time the condition, read before
               each, comes out as a constant that is true; the loop ends where it is a constant that is false.
               Where it is not known (or after ur times) what is left is an ordinary loop. */
            Token *ctk, *stk, *btk, semi;
            u32 cn, sn, bn, copies = 0, c, cnt, fac = 0, j;
            u32 tidpu = 0, tidk = 0, tidd = 0; /* a loop from threadIdx run tidk times by every thread (tidd more by some): tidpu copies a round */
            i64 tidst = 0;                       /* (its step) */
            u64 cv = 0;
            int done = 0, pu = 0; /* (pu: fac copies in a loop, unasked) */
            grab_to(T_SEMI);
            next();
            ctk = grab_done(&cn, 0);
            semi = ctk[cn - 1];
            grab_to(T_RPAREN);
            stk = grab_done(&sn, &semi);
            expect(T_RPAREN);
            ngrab = 0;
            grabbing = 1;
            skip_statement();
            btk = grab_done(&bn, 0);
            if (!unroll_step(uv, stk, sn, 0) || unroll_writes(uv->name, btk, bn) || unroll_writes(uv->name, ctk, cn))
                ur = 0, au = 0; /* not a loop that counts in a way that is understood: an ordinary one */
            if (tidu && !unroll_tid_cond(uv, ctk, cn))
                ur = 0, au = 0;
            if (opt_autolog && !au)
                warn_at(for_loc, "loop %u: step / writes", au_n);
            if (au) {
                /* how often the loop runs, if reading the condition with the counter known tells */
                i64 v = uval;
                u32 k, keep = F->cur;
                u32 kfull = cur_fn_dev ? UNROLL_AUTO_N : UNROLL_HOST_N;
                int part = cur_fn_dev && !tidu && !opt_nopunroll; /* (may become a loop of several copies) */
                u32 klim = part || (tidu && cur_fn_maxntid && !opt_nopunroll && !opt_notidpu) ? UNROLL_PART_N : kfull;
                F->cur = ir_new_block(F); /* what reading the condition writes is never run */
                for (k = 0; k <= klim; k++) {
                    v = unroll_fit(uv->ty, v);
                    uv->cv = 1;
                    uv->val = v;
                    replay(ctk, cn);
                    unroll_probe = uv;
                    expr(&e);
                    unroll_probe = 0;
                    rvalue(&e);
                    c = to_bool(&e);
                    expect(T_SEMI);
                    if (!ir_is_const(F, c, &cv)) {
                        if (opt_autolog)
                            warn_at(for_loc, "loop %u: condition not constant at %u", au_n, k);
                        break;
                    }
                    if (!cv) {
                        int fits, line;
                        if (opt_autolog && !(k && (u64)k * bn <= (cur_fn_dev ? UNROLL_AUTO_SIZE : UNROLL_HOST_SIZE) && unroll_plain(btk, bn)))
                            warn_at(for_loc, "loop %u: %u times %u tokens, or not plain", au_n, k, bn);
                        line = cur_fn_dev && !tidu && !opt_nopunroll && unroll_straight(btk, bn);
                        fits = k && k <= kfull && (u64)k * bn <= (line ? UNROLL_AUTO_LINE_SIZE : cur_fn_dev ? UNROLL_AUTO_SIZE : UNROLL_HOST_SIZE);
                        part = part && k >= 4;
                        if (tidu && k > UNROLL_TID_N && k <= UNROLL_PART_N && cur_fn_dev && cur_fn_maxntid && !opt_nopunroll && !opt_notidpu &&
                            unroll_plain(btk, bn) && auto_n < opt_automax) {
                            /* A loop from threadIdx too long for guarded copies, "for (e = threadIdx.x; e < 1536; e += 64)"
                               under launch_bounds(64): if the last thread the kernel may have runs it as often as the
                               first, every thread does, and it is a counted loop: copies in a loop, the test once a
                               round. (ufsm's attention kernels stage 32 keys of 48 floats so, two loads a round, 24
                               rounds a tile: k_attn_dq 7.0 -> 2.4 ms with the 48-value loop above, nvcc 2.7.)
                               If the last thread runs it kmin times and the first k = kmin + d (d < the copies), the
                               round is taken while a whole round is left (the condition read with the counter fc - 1
                               steps on: every thread takes as many rounds), and d guarded copies follow: nwc's
                               staging of a tile, "for (e = threadIdx.x; e < 4096; e += 288)", 14 or 15 times, was a
                               loop of one, a round trip to memory each time (nvcc makes 4 copies). */
                            i64 hv = (i64)cur_fn_maxntid - 1, h0 = hv, st = 0;
                            u32 q, fc = UNROLL_PART_FAC, kmin = 0;
                            int same = 1, lin = 1;
                            {
                                i64 z = 0;
                                unroll_quiet = 1;
                                if (!unroll_step(uv, stk, sn, &z) || z <= 0)
                                    lin = 0;
                                unroll_quiet = 0;
                                st = z;
                            }
                            for (q = 0; q <= k && same; q++) {
                                hv = unroll_fit(uv->ty, hv);
                                uv->cv = 1;
                                uv->val = hv;
                                replay(ctk, cn);
                                unroll_probe = uv;
                                expr(&e);
                                unroll_probe = 0;
                                rvalue(&e);
                                c = to_bool(&e);
                                expect(T_SEMI);
                                if (!ir_is_const(F, c, &cv))
                                    same = 0;
                                else if (!cv) {
                                    kmin = q;
                                    break;
                                }
                                unroll_quiet = 1;
                                if (!unroll_step(uv, stk, sn, &hv))
                                    same = 0;
                                else if (lin && hv != h0 + (i64)(q + 1) * st)
                                    lin = 0;
                                unroll_quiet = 0;
                            }
                            if (same && kmin < k && (!lin || k - kmin > 2 || type_size(uv->ty) < 4 ||
                                                     (u64)h0 + (u64)k * (u64)st + (u64)UNROLL_PART_FAC * (u64)st >= 0x7fffffffu))
                                same = 0;
                            if (q > k)
                                same = 0;
                            while (fc > 1 && (fc * 2 > kmin || (u64)fc * bn > (kmin < k ? UNROLL_TID_PART_SIZE : UNROLL_AUTO_SIZE) || fc <= k - kmin))
                                fc >>= 1;
                            if (same && fc > 1 && kmin) {
                                auto_n++;
                                tidpu = fc;
                                tidk = kmin;
                                tidd = k - kmin;
                                tidst = st;
                                if (opt_autolog)
                                    warn_at(tok.loc, "loop %u from threadIdx: %u to %u times: a loop of %u copies", auto_n, kmin, k, fc);
                            }
                        } else
                        if ((fits || part) && unroll_plain(btk, bn) && auto_n < opt_automax && (!tidu || k <= UNROLL_TID_N)) {
                            /* how much code the body is, the loops inside it unrolled: it is read once, into
                               blocks that are never run */
                            u32 n0 = F->nins, s_break = break_blk, s_cont = cont_blk, grown, nb0 = F->nblk, bq;
                            int s_bl = break_level, s_cl = cont_level, gload = 0;
                            F->cur = ir_new_block(F);
                            break_blk = cont_blk = ir_new_block(F);
                            break_level = cont_level = level;
                            uv->val = unroll_fit(uv->ty, uval);
                            replay(btk, bn);
                            substatement();
                            break_blk = s_break;
                            cont_blk = s_cont;
                            break_level = s_bl;
                            cont_level = s_cl;
                            grown = F->nins - n0;
                            if (!cur_fn_dev && !getenv("MCC_NOUNROLLINL")) {
                                /* host code: with what the body's calls bring when they are inlined (inline_grows) */
                                u32 q;
                                for (q = n0; q < F->nins; q++)
                                    if (F->ins[q].op == OP_CALL) {
                                        Ins *ce = &F->ins[ir_resolve(F, F->ins[q].c)];
                                        if (ce->op == OP_ADDR && ce->b == 0)
                                            grown += inline_grows(ce->a);
                                    }
                            }
                            /* (a load behind a test, "x[d] = act ? in[d] : 0": one run of code to look at, but the
                               load stays in its own block, ptxas does not unroll the loop, and the thread waits for
                               memory once a round: ufsm's k_attn_dq copied 48 values so, 7.0 ms where nvcc's
                               front end, which made 4 copies, had 2.7. Such a body is not left to ptxas.) */
                            for (bq = nb0 + 2; bq < F->nblk && !gload && !opt_nogload; bq++) {
                                u32 q;
                                for (q = F->blk[bq].first; q; q = F->ins[q].next)
                                    if (F->ins[q].op == OP_LOAD && F->ins[F->ins[q].a].op != OP_SLOT) {
                                        gload = 1;
                                        break;
                                    }
                            }
                            if (fits && ((u64)grown * k <= (line ? UNROLL_AUTO_LINE_INS : cur_fn_dev ? UNROLL_AUTO_INS : getenv("MCC_UNROLLINS") ? (u32)atoi(getenv("MCC_UNROLLINS")) : UNROLL_HOST_INS) ||
                                (!cur_fn_dev && k >= 4 && (u64)grown * k <= UNROLL_HOST_LINE && unroll_straight(btk, bn)))) {
                                auto_n++;
                                ur = k + 1;
                                if (tidu) {
                                    /* which copies need their test: the counter at its largest (the kernel's
                                       launch_bounds less one, else 1023) plus j steps may fail it */
                                    i64 hv = (i64)(cur_fn_maxntid ? cur_fn_maxntid : 1024) - 1;
                                    u32 q;
                                    for (q = 0; q < k && q < UNROLL_TID_N; q++) {
                                        hv = unroll_fit(uv->ty, hv);
                                        uv->cv = 1;
                                        uv->val = hv;
                                        replay(ctk, cn);
                                        unroll_probe = uv;
                                        expr(&e);
                                        unroll_probe = 0;
                                        rvalue(&e);
                                        c = to_bool(&e);
                                        expect(T_SEMI);
                                        tidg[q] = (u8)!(ir_is_const(F, c, &cv) && cv);
                                        unroll_quiet = 1;
                                        if (!unroll_step(uv, stk, sn, &hv))
                                            tidg[q] = 1;
                                        unroll_quiet = 0;
                                    }
                                }
                                if (opt_autolog)
                                    warn_at(tok.loc, "loop %u unrolled unasked: %u times %u instructions", auto_n, k, grown);
                            } else if (part && (opt_punroll || (u64)grown * k > UNROLL_PART_LINE || gload || !unroll_straight(btk, bn))) {
                                u32 fc = opt_punroll ? opt_punroll : UNROLL_PART_FAC;
                                while (fc > 1 && (fc * 2 > k || (!opt_punroll && (u64)grown * fc > UNROLL_AUTO_INS)))
                                    fc >>= 1;
                                if (fc > 1) {
                                    auto_n++;
                                    fac = fc;
                                    ur = k % fc;
                                    pu = 1;
                                    if (opt_autolog)
                                        warn_at(tok.loc, "loop %u: %u times %u instructions: a loop of %u copies", auto_n, k, grown, fc);
                                } else if (opt_autolog)
                                    warn_at(for_loc, "loop %u: %u times %u instructions: too many", au_n, k, grown);
                            } else if (opt_autolog) {
                                warn_at(for_loc, "loop %u: %u times %u instructions: too many", au_n, k, grown);
                            }
                        }
                        break;
                    }
                    {
                        i64 pv = v;
                        unroll_quiet = 1;
                        if (!unroll_step(uv, stk, sn, &v) || (tidu && v <= pv))
                            k = klim;
                        unroll_quiet = 0;
                    }
                }
                uv->cv = 0;
                F->cur = keep;
            }
            if (ur > 1 && ur < 65536 && !au && !opt_unrollpeel) {
                /* #pragma unroll N, a loop that runs a known T > N times: T % N copies, then a loop whose body is N
                   copies (as nvcc reads it), not N copies and then a loop of one */
                i64 v = uval;
                u32 k, keep = F->cur;
                F->cur = ir_new_block(F); /* what reading the condition writes is never run */
                for (k = 0; k <= 4096; k++) {
                    v = unroll_fit(uv->ty, v);
                    uv->cv = 1;
                    uv->val = v;
                    replay(ctk, cn);
                    expr(&e);
                    rvalue(&e);
                    c = to_bool(&e);
                    expect(T_SEMI);
                    if (!ir_is_const(F, c, &cv))
                        break;
                    if (!cv) {
                        if (k > ur) {
                            fac = ur;
                            ur = k % fac;
                        }
                        break;
                    }
                    unroll_quiet = 1;
                    if (!unroll_step(uv, stk, sn, &v))
                        k = 4096;
                    unroll_quiet = 0;
                }
                uv->cv = 0;
                F->cur = keep;
            }
            end = ir_new_block(F);
            if (tidpu) {
                /* tidk % tidpu single copies, then a loop of tidpu copies with the test at its end (the counter a variable) */
                u32 hdr = 0, total = tidk % tidpu + tidpu;
                for (j = 0; j < total; j++) {
                    if (j == tidk % tidpu) {
                        hdr = ir_new_block(F);
                        ir_jmp(F, hdr);
                        F->cur = hdr;
                        F->blk[hdr].lhdr = 1;
                    }
                    cnt = ir_new_block(F);
                    break_blk = end;
                    break_level = level;
                    cont_blk = cnt;
                    cont_level = level;
                    replay(btk, bn);
                    substatement();
                    ir_jmp(F, cnt);
                    F->cur = cnt;
                    replay(stk, sn);
                    if (tok.kind != T_SEMI)
                        expr(&e);
                    expect(T_SEMI);
                }
                if (tidd) {
                    /* another round while a whole one is left: the condition read as "e + (fc - 1) * step < N" */
                    Token *rt = (Token *)xmalloc((cn + 2) * sizeof(Token));
                    char *num = (char *)xmalloc(24);
                    u32 tail = ir_new_block(F);
                    sprintf(num, "%ld", (long)((i64)(tidpu - 1) * tidst));
                    rt[0] = ctk[0];
                    rt[1] = ctk[1];
                    rt[1].kind = T_PLUS;
                    rt[2] = ctk[0];
                    rt[2].kind = T_NUM;
                    rt[2].flags = 0;
                    rt[2].p = num;
                    rt[2].v = (u32)strlen(num);
                    memcpy(rt + 3, ctk + 1, (cn - 1) * sizeof(Token));
                    replay(rt, cn + 2);
                    expr(&e);
                    rvalue(&e);
                    c = to_bool(&e);
                    expect(T_SEMI);
                    ir_br(F, c, hdr, tail);
                    F->cur = tail;
                    /* the tidd iterations some threads have left: guarded copies */
                    for (j = 0; j < tidd; j++) {
                        u32 bb = ir_new_block(F);
                        replay(ctk, cn);
                        expr(&e);
                        rvalue(&e);
                        c = to_bool(&e);
                        expect(T_SEMI);
                        ir_br(F, c, bb, end);
                        F->cur = bb;
                        cnt = ir_new_block(F);
                        break_blk = end;
                        break_level = level;
                        cont_blk = cnt;
                        cont_level = level;
                        replay(btk, bn);
                        substatement();
                        ir_jmp(F, cnt);
                        F->cur = cnt;
                        replay(stk, sn);
                        if (tok.kind != T_SEMI)
                            expr(&e);
                        expect(T_SEMI);
                    }
                    ir_jmp(F, end);
                    F->cur = end;
                    pop_scope();
                    break;
                }
                replay(ctk, cn);
                expr(&e);
                rvalue(&e);
                c = to_bool(&e);
                expect(T_SEMI);
                ir_br(F, c, hdr, end);
                F->cur = end;
                pop_scope();
                break;
            }
            if (tidu && au && ur > 1) {
                /* ur - 1 guarded copies (the counter a variable): the test, the body, the step; the loop cannot run more often */
                for (j = 0; j + 1 < ur; j++) {
                    if (tidg[j]) { /* (a copy every thread runs has no test: straight-line code, its loads in flight together) */
                        u32 bb = ir_new_block(F);
                        replay(ctk, cn);
                        expr(&e);
                        rvalue(&e);
                        c = to_bool(&e);
                        expect(T_SEMI);
                        ir_br(F, c, bb, end);
                        F->cur = bb;
                    }
                    cnt = ir_new_block(F);
                    break_blk = end;
                    break_level = level;
                    cont_blk = cnt;
                    cont_level = level;
                    replay(btk, bn);
                    substatement();
                    ir_jmp(F, cnt);
                    F->cur = cnt;
                    replay(stk, sn);
                    if (tok.kind != T_SEMI)
                        expr(&e);
                    expect(T_SEMI);
                }
                ir_jmp(F, end);
                F->cur = end;
                pop_scope();
                break;
            }
            for (;;) {
                /* the counter is a constant while the condition and the body are read (and has its value in memory) */
                uval = unroll_fit(uv->ty, uval);
                if (!tidu) /* (a counter from threadIdx has its value already) */
                    store_val(uv->ty, ir_slot_addr(F, uv->slot, 0), ir_const(F, type_ir(uv->ty), (u64)uval));
                uv->cv = (u8)(ur != 0);
                uv->val = uval;
                replay(ctk, cn);
                unroll_probe = uv;
                expr(&e);
                unroll_probe = 0;
                rvalue(&e);
                c = to_bool(&e);
                expect(T_SEMI);
                if (!ir_is_const(F, c, &cv) || copies >= ur || ((u64)copies + 1) * bn > 3000000) {
                    if (asked && !copies && ur && !ir_is_const(F, c, &cv))
                        warn_at(for_loc, "#pragma unroll: how often the loop runs is not known when it is compiled: it stays a loop");
                    break;
                }
                if (!cv) {
                    done = 1;
                    break;
                }
                cnt = ir_new_block(F);
                break_blk = end;
                break_level = level;
                cont_blk = cnt;
                cont_level = level;
                replay(btk, bn);
                substatement();
                ir_jmp(F, cnt);
                F->cur = cnt;
                unroll_step(uv, stk, sn, &uval);
                copies++;
            }
            uv->cv = 0;
            if (done) {
                ir_jmp(F, end);
            } else {
                body = ir_new_block(F);
                step = ir_new_block(F);
                ir_br(F, c, body, end);
                F->cur = step;
                replay(stk, sn);
                if (tok.kind != T_SEMI)
                    expr(&e);
                expect(T_SEMI);
                replay(ctk, cn);
                expr(&e);
                rvalue(&e);
                ir_br(F, to_bool(&e), body, end);
                expect(T_SEMI);
                F->cur = body;
                F->blk[body].lhdr = 1;
                F->blk[body].nounroll = fac != 0 && !pu; /* (asked for: so many copies and no more) */
                for (j = 0; j < (fac ? fac : 1); j++) {
                    /* (fac copies: the condition holds between them, the loop running a multiple of fac times) */
                    cnt = j + 1 < fac ? ir_new_block(F) : step;
                    break_blk = end;
                    break_level = level;
                    cont_blk = cnt;
                    cont_level = level;
                    replay(btk, bn);
                    substatement();
                    ir_jmp(F, cnt);
                    if (cnt != step) {
                        F->cur = cnt;
                        replay(stk, sn);
                        if (tok.kind != T_SEMI)
                            expr(&e);
                        expect(T_SEMI);
                    }
                }
            }
            F->cur = end;
            pop_scope();
            break;
        }
        if (asked && (!uv || (tidu && auto_n == an0)))
            warn_at(for_loc, !uv ? "#pragma unroll: the loop has no counter that starts at a constant or at threadIdx: it stays a loop"
                                 : "#pragma unroll: the loop from threadIdx is too long or too large for copies: it stays a loop");
        if (ur || au) {
            body = ir_new_block(F);
            step = ir_new_block(F);
            end = ir_new_block(F);
        }
        if (tok.kind != T_SEMI) {
            if (opt_size) {
                test = ir_new_block(F);
                ir_jmp(F, test);
                F->cur = 0;
            }
            rec_start();
            expr(&e);
            rvalue(&e);
            ir_br(F, to_bool(&e), body, end);
            expect(T_SEMI);
            for (n = 0; n < nrec; n++) {
                int kd = rec[n].kind;
                if (kd == T_LPAREN || kd == T_LBRACK || kd == T_LBRACE)
                    depth++;
                else if (kd == T_RPAREN || kd == T_RBRACK || kd == T_RBRACE)
                    depth--;
                else if (kd == T_SEMI && depth == 0)
                    break;
            }
            n++;
            ct = rec_stop(n);
        } else {
            ir_jmp(F, body);
            expect(T_SEMI);
        }
        F->cur = step;
        if (tok.kind != T_RPAREN)
            expr(&e);
        expect(T_RPAREN);
        if (ct) {
            if (test) {
                ir_jmp(F, test);
                F->cur = test;
            }
            replay(ct, n);
            expr(&e);
            rvalue(&e);
            ir_br(F, to_bool(&e), body, end);
            expect(T_SEMI);
        } else {
            ir_jmp(F, body);
        }
        F->cur = body;
        F->blk[body].lhdr = 1;
        F->blk[body].nounroll = (u8)once;
        break_blk = end;
        break_level = level;
        cont_blk = step;
        cont_level = level;
        substatement();
        ir_jmp(F, step);
        F->cur = end;
        pop_scope();
        break;
    }
    case KW(KW_SWITCH): {
        Switch sw;
        u32 dispatch = ir_new_block(F), end = ir_new_block(F), v, n;
        next();
        expect(T_LPAREN);
        expr(&e);
        rvalue(&e);
        expect(T_RPAREN);
        if (!type_is_int(e.ty))
            error_at(loc, "switch quantity is not an integer");
        convert(&e, type_promote(e.ty));
        v = e.v;
        sw.first_case = ncases;
        sw.default_blk = 0;
        sw.ty = e.ty;
        sw.outer = cur_switch;
        cur_switch = &sw;
        ir_jmp(F, dispatch);
        break_blk = end;
        break_level = level;
        substatement();
        ir_jmp(F, end);
        cur_switch = sw.outer;
        n = ncases - sw.first_case;
        /* in the order of the type: the search below compares as the type does (an unsigned long's cases from
           2^63 up were sorted as negative, before the others, and the search then missed them) */
        case_uns = type_is_unsigned(sw.ty);
        if (n)
            qsort(cases + sw.first_case, n, sizeof(Case), case_cmp);
        {
            u32 k;
            for (k = 1; k < n; k++)
                if (case_uns ? (u64)cases[sw.first_case + k].val <= (u64)cases[sw.first_case + k - 1].hi
                             : cases[sw.first_case + k].val <= cases[sw.first_case + k - 1].hi)
                    error_at(loc, "duplicate case value");
        }
        F->cur = dispatch;
        switch_dispatch(v, type_ir(sw.ty), type_is_unsigned(sw.ty), cases + sw.first_case, 0, n,
                        sw.default_blk ? sw.default_blk : end);
        ncases = sw.first_case;
        F->cur = end;
        break;
    }
    case KW(KW_CASE):
    case KW(KW_DEFAULT): {
        u32 blk = ir_new_block(F);
        if (!cur_switch)
            error_at(loc, "case label outside a switch");
        if (tok.kind == KW(KW_CASE)) {
            i64 val, hi;
            next();
            val = hi = const_int_expr();
            if (accept(T_ELLIPSIS)) /* GNU: case lo ... hi */
                hi = const_int_expr();
            if (type_ir(cur_switch->ty) == IT_I32) {
                val = type_is_unsigned(cur_switch->ty) ? (i64)(u32)val : (i64)(i32)val;
                hi = type_is_unsigned(cur_switch->ty) ? (i64)(u32)hi : (i64)(i32)hi;
            }
            if (type_is_unsigned(cur_switch->ty) ? (u64)hi < (u64)val : hi < val)
                error_at(loc, "case range is empty");
            if (ncases == cases_cap) {
                cases_cap = cases_cap ? cases_cap * 2 : 64;
                cases = (Case *)xrealloc(cases, cases_cap * sizeof(Case));
            }
            cases[ncases].val = val;
            cases[ncases].hi = hi;
            cases[ncases].blk = blk;
            ncases++;
        } else {
            next();
            if (cur_switch->default_blk)
                error_at(loc, "multiple default labels");
            cur_switch->default_blk = blk;
        }
        expect(T_COLON);
        ir_jmp(F, blk);
        F->cur = blk;
        if (tok.kind == T_RBRACE)
            return; /* C23: a label at the end of a block */
        if (is_declstart(&tok) && !(tok.kind == T_IDENT && peek()->kind == T_COLON))
            declaration(0); /* C23: and before a declaration */
        else
            statement();
        return;
    }
    case KW(KW_BREAK):
        next();
        if (!break_blk)
            error_at(loc, "break outside a loop or switch");
        if (ncleanup)
            cleanups_run(break_level);
        ir_jmp(F, break_blk);
        expect(T_SEMI);
        return;
    case KW(KW_CONTINUE):
        next();
        if (!cont_blk)
            error_at(loc, "continue outside a loop");
        if (ncleanup)
            cleanups_run(cont_level);
        ir_jmp(F, cont_blk);
        expect(T_SEMI);
        return;
    case KW(KW_RETURN):
        next();
        if (inl.on) {
            inline_return();
            return;
        }
        if (cur_ret->kind == TY_REF) {
            ref_bind = 1;
            expr(&e);
            ref_bind = 0;
            ref_addr(&e, cur_ret->base);
            ret_ins(e.v);
            expect(T_SEMI);
            return;
        }
        if (tok.kind != T_SEMI) {
            if (opt_cxx && tok.kind == T_LBRACE && cur_ret->kind != TY_VOID)
                compound_literal(&e, unqual(cur_ret));
            else
                expr(&e);
            rvalue(&e);
            if (!opt_cxx && cur_ret->kind == TY_VOID && e.ty->kind != TY_VOID)
                error_at(loc, "'return' with a value in a function returning void");
            qual_keep(&e, cur_ret, loc, "return");
            if (cur_ret->kind != TY_VOID)
                int_ptr(&e, cur_ret, loc, "return");
            if (cur_ret->kind != TY_VOID)
                ptr_conv(&e, cur_ret, loc, "return");
            if (cur_ret->kind != TY_VOID)
                narrow_conv(&e, cur_ret, loc, "return");
            if (cur_ret->kind != TY_VOID && special_pair(cur_ret, e.ty))
                convert(&e, cur_ret);
            if (cur_ret->kind == TY_VOID) {
                ret_ins(0);
            } else if (vec_abi(cur_ret)) {
                if ((VK(cur_ret) ? !VK(e.ty) : !type_is_record(e.ty) || e.ty->canon != cur_ret->canon) ||
                    type_size(e.ty) != type_size(cur_ret))
                    error_at(loc, "incompatible return type");
                ret_ins(ir_load(F, vec_ity(vec_abi(cur_ret)), vec_abi(cur_ret), e.v));
            } else if (type_is_record(cur_ret)) {
                if (!type_is_record(e.ty) || e.ty->canon != cur_ret->canon)
                    error_at(loc, "incompatible return type");
                emit_mem(OP_MEMCPY, ir_load(F, IT_I64, M_64, sret_slot), e.v, type_size(cur_ret), type_align(cur_ret));
                ret_ins(0);
            } else if (type_is_128(cur_ret)) {
                u32 to;
                if (!type_is_scalar(e.ty))
                    error_at(loc, "incompatible return type");
                convert(&e, cur_ret);
                to = ir_load(F, IT_I64, M_64, sret_slot);
                ir_store(F, M_64, to, e.v);
                ir_store(F, M_64, ir_ins(F, OP_ADD, IT_I64, to, ir_const(F, IT_I64, 8)), e.hi);
                ret_ins(0);
            } else {
                if (!type_is_scalar(e.ty))
                    error_at(loc, "incompatible return type");
                convert(&e, cur_ret);
                ret_ins(e.v);
            }
        } else {
            /* (C89 allowed it; C99 6.8.6.4p1 made it a constraint) */
            if (!opt_cxx && opt_c99 && cur_ret->kind != TY_VOID)
                error_at(loc, "'return' with no value in a function returning non-void");
            if (vec_abi(cur_ret))
                ret_ins(ir_const(F, vec_ity(vec_abi(cur_ret)), 0));
            else if (cur_ret->kind == TY_VOID || type_is_record(cur_ret) || type_is_128(cur_ret))
                ret_ins(0);
            else if (type_is_float(cur_ret))
                ret_ins(ir_fconst(F, type_ir(cur_ret), 0.0));
            else
                ret_ins(ir_const(F, type_ir(cur_ret), 0));
        }
        expect(T_SEMI);
        return;
    case KW(KW_GOTO): {
        Label *l;
        next();
        if (tok.kind == T_STAR) { /* GNU: goto *p, by way of the function's one dispatch block */
            next();
            expr(&e);
            rvalue(&e);
            if (!cgoto_blk) {
                cgoto_blk = ir_new_block(F);
                cgoto_slot = ir_new_slot(F, 8, 8);
            }
            if (F->cur) {
                ir_store(F, M_64, ir_slot_addr(F, cgoto_slot, 0), e.v);
                ir_jmp(F, cgoto_blk);
            }
            expect(T_SEMI);
            return;
        }
        if (tok.kind != T_IDENT)
            error_at(tok.loc, "expected label name");
        l = get_label(tok.v);
        next();
        ir_jmp(F, l->blk);
        expect(T_SEMI);
        return;
    }
    case T_IDENT:
        if (peek()->kind == T_COLON) {
            Label *l = get_label(tok.v);
            if (l->defined)
                error_at(loc, "duplicate label '%s'", intern_str(tok.v));
            l->defined = 1;
            fn_nlabels++;
            next();
            next();
            ir_jmp(F, l->blk);
            F->cur = l->blk;
            if (tok.kind == KW(KW_ATTRIBUTE)) {
                Attr la;
                attributes(&la);
            }
            if (tok.kind == T_RBRACE)
                return; /* GNU: a label at the end of a block */
            if (is_declstart(&tok) && !(tok.kind == T_IDENT && peek()->kind == T_COLON)) {
                declaration(0); /* (C23 and C++: a label before a declaration) */
                return;
            }
            sv_pending = want;
            statement();
            return;
        }
        /* fall through */
    default:
        nd_call = 0;
        expr(&e);
        if (!want && nd_call && e.v == nd_call && e.ty->kind != TY_VOID)
            warnw(W_UNUSED_RESULT, loc, "the value of a call of a function declared nodiscard is discarded");
        if (want) {
            rvalue(&e);
            sv_val = e;
            sv_has = 1;
        }
        expect(T_SEMI);
        return;
    }
    break_blk = saved_break;
    cont_blk = saved_cont;
    break_level = saved_bl;
    cont_level = saved_cl;
}

static u32 rbrace_loc; /* where the last block read ends */

static void compound(int new_scope)
{
    if (new_scope)
        push_scope();
    while (tok.kind != T_RBRACE) {
        if (tok.kind == T_EOF)
            error_at(tok.loc, "expected '}'");
        block_item();
    }
    if (ncleanup) {
        cleanups_run(level - 1);
        while (ncleanup && cleanups[ncleanup - 1].level >= level)
            ncleanup--;
    }
    rbrace_loc = tok.loc;
    next();
    if (new_scope)
        pop_scope();
}

static void block_item(void)
{
    if (F->fp & pp_fp_clear)
        F->fp &= (u8)~pp_fp_clear; /* a floating-point pragma inside the body: the whole function, from here to the back end */
    if (tok.kind == KW(KW_EXTENSION) && is_declstart(peek()))
        next();
    if (opt_cxx && tok.kind == T_IDENT && decl_qualified()) {
        /* Class<args>::member: a type, which starts a declaration, or a function or a constant, which does not */
        static u32 seq;
        char tmp[32];
        Token it;
        u32 loc = tok.loc;
        Type *t = cxx_named_type();
        Sym *al;
        if (cxx_member) {
            al = (Sym *)arena_alloc(&A, sizeof(Sym));
            *al = *cxx_member;
            cxx_member = 0;
        } else {
            al = new_sym(0, SK_TYPEDEF, t);
        }
        sprintf(tmp, "__cxx_b%u", seq++);
        al->name = intern_cstr(tmp);
        al->real = 0;
        bind(al);
        memset(&it, 0, sizeof it);
        it.kind = T_IDENT;
        it.v = al->name;
        it.loc = loc;
        replay(&it, 1);
    }
    if (is_declstart(&tok) && !(tok.kind == T_IDENT && peek()->kind == T_COLON))
        declaration(0);
    else
        statement();
}

/* ---- functions ---- */

/* Linux target: functions wait, as parsed, until they are needed. */
typedef struct LazyFn {
    u32 sec;
    u8 has, done, noemit;
    u8 dev;    /* CUDA: 1 device code only, 2 host and device */
    u8 kernel; /* CUDA: a __global__ function */
    u8 ptx;    /* its PTX has been written */
    u32 maxntid; /* a kernel's launch_bounds */
    u32 cluster; /* and its cluster_dims */
    u32 maxnreg; /* and its maxnreg */
    /* a kernel that is an instance of one with a [[mcc::static]] parameter: what all its launches have in common.
       fact_mask bit 0-2: fact_grid[0..2] is the grid's x / y / z at every launch; bit 3-5: fact_block; bit 6:
       fact_shared, the bytes of dynamic shared memory. 0: nothing is known (and for every other kernel) */
    u32 fact_grid[3], fact_block[3], fact_shared;
    u8 fact_mask;
} LazyFn;

static LazyFn *lazy;
static u32 nlazy;

static void nlazy_reset(void)
{
    if (nlazy)
        memset(lazy, 0, nlazy * sizeof(LazyFn));
    shared_seq = shared_gseq = 0, shared_fn = "";
}

static LazyFn *lazy_fn(u32 sym)
{
    if (sym >= nlazy) {
        u32 n = nlazy ? nlazy : 256;
        while (n <= sym)
            n *= 2;
        lazy = (LazyFn *)xrealloc(lazy, n * sizeof(LazyFn));
        memset(lazy + nlazy, 0, (n - nlazy) * sizeof(LazyFn));
        nlazy = n;
    }
    return &lazy[sym];
}

static void lazy_facts(u32 sym, const u32 *v, u8 mask)
{
    LazyFn *lf = lazy_fn(sym);
    memcpy(lf->fact_grid, v, sizeof lf->fact_grid);
    memcpy(lf->fact_block, v + 3, sizeof lf->fact_block);
    lf->fact_shared = v[6];
    lf->fact_mask = mask;
}

static u32 *defer_gen, ndefer_gen, capdefer_gen; /* functions to generate at the end of the unit, in order */

static void lazy_generate(u32 sym)
{
    u32 sec = lazy[sym].sec;
    lazy[sym].done = 1;
    func_realise(fn_func, sym);
    func_unstash(fn_func, sym);
    arm64_text_sec = (int)sec;
    arm64_gen(fn_func, O);
    arm64_text_sec = SEC_TEXT;
    O->syms[sym].size = O->sec[sec].len - O->syms[sym].value;
}

/* Generates the functions put aside that the code and data refer to. */
static void emit_lazy(void)
{
    u32 *seen = 0, nseen = 0, sec, k;
    for (;;) {
        int more = 0;
        if (nseen < O->nsec) {
            seen = (u32 *)xrealloc(seen, O->nsec * sizeof(u32));
            memset(seen + nseen, 0, (O->nsec - nseen) * sizeof(u32));
            nseen = O->nsec;
        }
        for (sec = 0; sec < nseen; sec++) {
            for (; seen[sec] < O->nrel[sec]; seen[sec]++) {
                u32 sym = O->rel[sec][seen[sec]].sym;
                if (sym < nlazy && lazy[sym].has && !lazy[sym].done && !lazy[sym].noemit && lazy[sym].dev != 1) {
                    lazy_generate(sym);
                    more = 1;
                }
                if (held_emit(O->rel[sec][seen[sec]].sym))
                    more = 1;
            }
        }
        /* and what assembly refers to but has not turned into relocations yet */
        for (sec = 0; (k = gas_pending(sec)) != 0; sec++) {
            if (k - 1 < nlazy && lazy[k - 1].has && !lazy[k - 1].done && !lazy[k - 1].noemit && lazy[k - 1].dev != 1) {
                lazy_generate(k - 1);
                more = 1;
            }
            if (held_emit(k - 1))
                more = 1;
        }
        if (!more && nseen == O->nsec)
            break;
    }
    free(seen);
}

/* CUDA: writes the unit's device code. Kernels come first, then whatever they call. */
static void ptx_one(u32 sym, int entry)
{
    lazy[sym].ptx = 1;
    ptx_fact_mask = entry ? lazy[sym].fact_mask : 0; /* (before the kernel is optimised: the numbers fold there) */
    ptx_fact_sym = sym;
    memcpy(ptx_fact, lazy[sym].fact_grid, 3 * sizeof(u32));
    memcpy(ptx_fact + 3, lazy[sym].fact_block, 3 * sizeof(u32));
    ptx_fact[6] = lazy[sym].fact_shared;
    opt_ntid = entry ? lazy[sym].maxntid & 0xffff : 0; /* (ir.c's umax_of: threadIdx below it while this kernel is optimised) */
    opt_kernel = entry;
    func_realise(fn_func, sym);
    func_unstash(fn_func, sym);
    opt_finish(fn_func);
    opt_ntid = 0;
    opt_kernel = 0;
    ptx_maxntid = entry ? lazy[sym].maxntid : 0;
    ptx_cluster = entry ? lazy[sym].cluster : 0;
    ptx_maxnreg = entry ? lazy[sym].maxnreg : 0;
    opt_drop_assumes(fn_func); /* (until ptx_gen reads the ranges and drops them itself) */
    ptx_gen(fn_func, O, entry);
}

static void emit_ptx(void)
{
    u32 k, sym;
    for (sym = 0; sym < nlazy; sym++)
        if (lazy[sym].has && lazy[sym].kernel && !lazy[sym].ptx) {
            ptx_one(sym, 1);
            /* on the host a kernel is only a name: launches go by it, and its address is an opaque handle */
            ir_func_reset(fn_func);
            fn_func->cur = ir_new_block(fn_func);
            fn_func->sym = sym;
            fn_func->name = "(kernel)";
            fn_func->ret_ty = IT_VOID;
            ir_ret(fn_func, 0);
            arm64_gen(fn_func, O);
        }
    while ((k = ptx_next_needed()) != 0) {
        sym = k - 1;
        if (sym < nlazy && lazy[sym].has && lazy[sym].dev)
            ptx_one(sym, 0);
        else
            ptx_extern(sym);
    }
    ptx_finish(O);
}

/* Branch to the label whose number is val, one of lo ... hi. */
static void cgoto_tree(u32 val, const u32 *blks, u32 lo, u32 hi)
{
    u32 mid, left, right;
    if (lo == hi) {
        ir_jmp(F, blks[lo]);
        return;
    }
    mid = lo + (hi - lo + 1) / 2;
    left = ir_new_block(F);
    right = ir_new_block(F);
    ir_br(F, ir_ins(F, OP_ULT, IT_I32, val, ir_const(F, IT_I64, mid)), left, right);
    F->cur = left;
    cgoto_tree(val, blks, lo, mid - 1);
    F->cur = right;
    cgoto_tree(val, blks, mid, hi);
}

static u8 knr_seen[128]; /* func_def: the names of a K&R identifier list that have their declaration */

static void func_def(Sym *s, Type *ty, u32 loc)
{
    Token *ptoks = decl_ptoks;
    u32 nptoks = decl_nptoks;
    u32 i, v, dw_fn_save;
    Label *l;

    if (s->defined)
        error_at(loc, "redefinition of '%s'", intern_str(s->name));
    s->defined = 1;
    if (s->aflags & AT_CTOR) {
        /* the program's start calls what this array lists */
        static const char zero[8];
        int sec;
        u64 off;
        if (opt_target != TARGET_LINUX)
            error_at(loc, "constructor functions are not supported for this target");
        sec = obj_section(O, intern_cstr(".init_array"), SF_ALLOC | SF_WRITE);
        off = obj_reserve(O, sec, 8, 8);
        buf_put(&O->sec[sec], zero, 8);
        obj_add_reloc(O, sec, (u32)off, R_ABS64, sym_obj(s), 0);
    }
    if (s->aflags & AT_DTOR) {
        /* and exit calls what this one lists, the last first */
        static const char zero[8];
        int sec;
        u64 off;
        if (opt_target != TARGET_LINUX)
            error_at(loc, "destructor functions are not supported for this target");
        sec = obj_section(O, intern_cstr(".fini_array"), SF_ALLOC | SF_WRITE);
        off = obj_reserve(O, sec, 8, 8);
        buf_put(&O->sec[sec], zero, 8);
        obj_add_reloc(O, sec, (u32)off, R_ABS64, sym_obj(s), 0);
    }
    F = fn_func;
    ir_func_reset(F);
    F->cur = ir_new_block(F);
    fn_entry = F->cur;
    fn_nlabels = 0;
    F->name = intern_str(s->name);
    cur_fn_name = F->name;
    memset(nsw_vals, 0, sizeof nsw_vals); /* nothing is known of the sums of the function before */
    F->sym = sym_obj(s);
    if (opt_debug)
        dwarf_func_loc(F->sym, loc, ty->base);
    ir_loc = loc;
    cur_fn_dev = opt_cuda && (s->aflags & (AT_GLOBAL | AT_DEVICE)) != 0;
    cur_fn_avx = (s->aflags & AT_AVX) != 0;
    cur_fn_chk = (opt_check_assume || (s->aflags & AT_CHECK_ASSUME)) && !cur_fn_dev; /* (device code: the PTX back end's) */
    cur_fn_avx512 = (s->aflags & AT_AVX512) != 0;
    cur_fn_pun = (s->aflags & AT_MAY_ALIAS) != 0;
    F->avx = (u8)(opt_avx || cur_fn_avx);
    {
        /* the function's floating-point mode: the options' (--cuda-fast-math: device code takes every liberty; host
           code of the unit: -ffast-math, as ever), then the pragmas in force here, then its own attributes. A
           device function that asks for IEEE arithmetic gets it like any other. */
        int m = ir_fp_mode();
        if (opt_fastmath && cur_fn_dev && ((s->aflags & AT_GLOBAL) || !(s->aflags & AT_HOST)))
            m |= FP_FAST;
        m = (m | pp_fp_set) & ~pp_fp_clear;
        if (s->aflags & AT_FPFAST)
            m |= FP_FAST;
        if (s->aflags & AT_FPSTRICT)
            m &= ~FP_FAST;
        if (s->aflags & AT_FPNOCONTRACT)
            m &= ~FP_CONTRACT;
        if (opt_rounding_math)
            m &= ~FP_RN;
        if (pp_fp_set || pp_fp_clear || (s->aflags & (AT_FPFAST | AT_FPSTRICT | AT_FPNOCONTRACT)))
            m |= FP_OWN;
        F->fp = (u8)m;
    }
    cur_fn_kernel = cur_fn_dev && (s->aflags & AT_GLOBAL) != 0;
    cur_fn_maxntid = cur_fn_kernel ? s->maxntid & 0xffff : 0;
    opt_dev_parse = cur_fn_dev && ((s->aflags & AT_GLOBAL) || !(s->aflags & AT_HOST)); /* (not what is host code as well) */
    cur_ret = ty->base;
    labels = 0;
    ncleanup = 0;
    nlabel_index = 0;
    cgoto_blk = cgoto_slot = 0;
    break_blk = cont_blk = 0;
    cur_switch = 0;
    push_scope();
    dw_fn_save = dw_fn_level;
    dw_fn_level = level;

    /* K&R parameter declarations; from C99 on each name of the list needs one (no implicit int), C23 has no identifier lists */
    if (ty->oldstyle && ty->nparams && !opt_cxx && opt_c23 && !(opt_permissive & PERM_IMPLICIT_INT))
        error_at(tok.loc, "old-style (K&R) parameter list in the definition of '%s'; C23 has no identifier lists", cur_fn_name);
    memset(knr_seen, 0, sizeof knr_seen);
    while (ty->oldstyle && tok.kind != T_LBRACE) {
        int storage;
        Type *base = declspec(&storage);
        for (;;) {
            u32 name = 0;
            Type *pt = declarator(base, &name);
            for (i = 0; i < ty->nparams; i++)
                if (ty->pnames[i] == name)
                    break;
            if (!name || i == ty->nparams)
                error_at(tok.loc, "declaration for a missing parameter");
            knr_seen[i] = 1;
            if (pt->kind == TY_ARRAY)
                pt = type_ptr(pt->base);
            else if (pt->kind == TY_FUNC)
                pt = type_ptr(pt);
            ty->params[i] = pt;
            if (!accept(T_COMMA))
                break;
        }
        expect(T_SEMI);
    }
    for (i = 0; ty->oldstyle && !opt_cxx && opt_c99 && i < ty->nparams; i++)
        if (!knr_seen[i]) {
            if (!(opt_permissive & PERM_IMPLICIT_INT))
                error_at(tok.loc, "parameter '%s' was not declared, defaults to 'int'; ISO C99 and later do not support implicit int",
                         intern_str(ty->pnames[i]));
            warn_at(tok.loc, "parameter '%s' was not declared, defaults to 'int' (implicit int)", intern_str(ty->pnames[i]));
        }

    F->ret_ty = (u8)(vec_abi(cur_ret) ? (vec_ity(vec_abi(cur_ret)))
                     : type_is_record(cur_ret) || type_is_128(cur_ret) ? IT_VOID : type_ir(cur_ret));
    F->variadic = ty->variadic;
    {
        static const struct Inl none;
        inl = none; /* returns leave this function */
    }
    if (type_is_128(cur_ret)) {
        v = ir_add_param(F, IT_I64);
        F->has_sret = 17; /* two doublewords in registers */
        sret_slot = ir_slot_addr(F, ir_new_slot(F, 8, 8), 0);
        ir_store(F, M_64, sret_slot, v);
    } else if (type_is_record(cur_ret) && !vec_abi(cur_ret)) {
        v = ir_add_param(F, IT_I64);
        F->has_sret = (u8)(abi_words(cur_ret) ? 1 + type_size(cur_ret) : 1);
        if (opt_arch == ARCH_X64) /* which halves come back in xmm registers */
            F->has_sret |= (u8)((x64_ret_flags(cur_ret) & IF_SSE0 ? 0x40 : 0) | (x64_ret_flags(cur_ret) & IF_SSE1 ? 0x80 : 0));
        sret_slot = ir_slot_addr(F, ir_new_slot(F, 8, 8), 0);
        ir_store(F, M_64, sret_slot, v);
    }
    cur_named_gr = cur_named_fr = 0;
    if (opt_arch == ARCH_X64 && F->has_sret == 1)
        cur_named_gr = 1;
    for (i = 0; i < ty->nparams; i++) {
        Type *pt = ty->params[i];
        Sym *p = new_sym(ty->pnames[i], SK_VAR, pt);
        u32 words = pt->kind == TY_REF ? 0 : abi_words(pt);
        p->local = 1;
        if (pt->kind == TY_REF) {
            /* C++: the address of the argument */
            cur_named_gr++;
            v = ir_add_param(F, IT_I64);
            p->ty = pt->base;
            p->slot = ir_new_slot(F, 8, 8);
            p->byref = 1;
            ir_store(F, M_64, ir_slot_addr(F, p->slot, 0), v);
        } else if (opt_target == TARGET_LINUX && type_is_record(pt) && type_complete(pt) && !type_size(pt)) {
            p->slot = ir_new_slot(F, 1, 1); /* empty: nothing was passed */
        } else if (opt_arch == ARCH_X64 && (type_is_record(pt) || type_is_128(pt))) {
            x64_param(p, pt);
        } else if (words || type_is_128(pt)) {
            /* one or two doublewords, kept in a slot that holds all of them */
            u32 addr;
            if (type_is_128(pt)) {
                words = 2;
                if ((cur_named_gr & 1) && cur_named_gr < 8) {
                    ir_add_param(F, IT_I64);
                    cur_named_gr++;
                }
            }
            if (words == 2 && cur_named_gr == 7) {
                ir_add_param(F, IT_I64);
                cur_named_gr++;
            }
            p->slot = ir_new_slot(F, 8 * words, type_align(pt) > 8 ? type_align(pt) : 8);
            addr = ir_slot_addr(F, p->slot, 0);
            ir_store(F, M_64, addr, ir_add_param(F, IT_I64));
            if (words == 2)
                ir_store(F, M_64, ir_slot_addr(F, p->slot, 8), ir_add_param(F, IT_I64));
            cur_named_gr += words;
        } else if (type_is_record(pt)) {
            cur_named_gr++;
            v = ir_add_param(F, IT_I64);
            if (!cur_fn_dev && opt_alias_roots() && F->ins[v].op == OP_PARAM)
                F->ins[v].flags = PARAM_PTR | PARAM_RESTRICT; /* (the caller's copy, made for this call: see x64_param) */
            if (cur_fn_kernel) {
                /* a kernel's: the launch made one copy for all the threads, and a thread may write its parameter
                   (tests/cuda/parmblk.cu, kesc: p.t[i + 1] -= 2 was seen by the thread next to it). So every
                   thread starts with a copy of its own. (x86-64 hands the block itself over: x64_param.) */
                p->slot = ir_new_slot(F, (u32)type_size(pt), type_align(pt) > 8 ? type_align(pt) : 8);
                emit_mem(OP_MEMCPY, ir_slot_addr(F, p->slot, 0), v, type_size(pt), type_align(pt));
            } else {
                p->slot = ir_new_slot(F, 8, 8);
                p->byref = 1;
                ir_store(F, M_64, ir_slot_addr(F, p->slot, 0), v);
            }
        } else if (ty->oldstyle && pt->kind == TY_FLOAT) {
            v = ir_add_param(F, IT_F64);
            p->slot = ir_new_slot(F, 4, 4);
            ir_store(F, M_F32, ir_slot_addr(F, p->slot, 0), ir_ins(F, OP_FTRUNC, IT_F32, v, 0));
        } else {
            v = abi_extend(pt, ir_add_param(F, type_ir(pt)));
            /* a pointer parameter is the root of the addresses made from it (opt.c, roots_apart): x86-64 host code, and
               device code compiled there (a kernel's or a device function's __restrict__; MCC_NODEVRESTRICT: not) */
            if (opt_alias_roots() && pt->kind == TY_PTR && F->ins[v].op == OP_PARAM)
                F->ins[v].flags = (u8)(PARAM_PTR | (pt->restr ? PARAM_RESTRICT : 0));
            if (cur_fn_kernel && pt->kind == TY_PTR && F->ins[v].op == OP_PARAM)
                F->ins[v].mem = pt->restr && (pt->base->quals & Q_CONST) ? PARAM_GLOBAL_NC : PARAM_GLOBAL;
            p->slot = ir_new_slot(F, type_size(pt), type_align(pt));
            store_val(pt, ir_slot_addr(F, p->slot, 0), v);
            if (type_is_float(pt))
                cur_named_fr++;
            else
                cur_named_gr++;
        }
        if (p->name) {
            binding_params = 1;
            bind(p);
            binding_params = 0;
        }
    }
    if (ptoks && tok.kind == T_LBRACE) {
        /* the parameter list a second time, for the sizes of arrays that were put off (see param_size_deferred):
           each parameter that is a pointer gets the type that is read now */
        replay(ptoks, nptoks);
        for (;;) {
            Type *t;
            Sym *p;
            u32 name = 0;
            int storage;
            Attr pa;
            if (accept(T_ELLIPSIS))
                break;
            t = declspec(&storage);
            t = declarator(t, &name);
            memset(&pa, 0, sizeof pa);
            decl_suffix(&pa);
            if (t->kind == TY_ARRAY) {
                Type *pt = type_ptr(t->base);
                p = name ? lookup(name) : 0;
                if (p && p->local && p->kind == SK_VAR && p->ty->kind == TY_PTR) {
                    pt->restr = p->ty->restr;
                    pt->quals = p->ty->quals;
                    p->ty = pt;
                }
            } else if (t->kind == TY_PTR && name) {
                p = lookup(name);
                if (p && p->local && p->kind == SK_VAR && p->ty->kind == TY_PTR) {
                    t->restr = p->ty->restr;
                    p->ty = t;
                }
            }
            if (!accept(T_COMMA))
                break;
        }
    }
    if (ms_cur && ms_cur->fn == s) {
        /* an instance: the static parameter's name is a constexpr object of its value */
        Ms *m = 0, *q;
        Sym *v;
        for (q = ms_all; q; q = q->next) {
            MsInst *in;
            for (in = q->insts; in; in = in->next)
                if (in == ms_cur)
                    m = q;
        }
        if (m && m->ty->pnames && m->ty->pnames[0]) {
            v = new_sym(m->ty->pnames[0], SK_VAR, type_qual(m->ty->params[0], Q_CONST));
            v->is_static = 1;
            v->defined = 1;
            v->objsym = ms_cur->val;
            bind(v);
        }
    }
    expect(T_LBRACE);
    cx_fn_parse = s->is_cx;
    cx_nsgn = 0;
    compound(0);
    pop_scope();
    dw_fn_level = dw_fn_save;

    if (F->cur && cur_ret->kind != TY_VOID && s->name != id_main && !cgoto_blk && warn_on(W_RETURN_TYPE) &&
        end_reached(F->cur))
        warnw(W_RETURN_TYPE, rbrace_loc, "the end of '%s', which returns a value, is reached without a return", intern_str(s->name));
    if (nr_cap)
        memset(nr_blk, 0, nr_cap);
    if (F->cur) {
        if (cur_ret->kind == TY_VOID || type_is_record(cur_ret) || type_is_128(cur_ret))
            ir_ret(F, 0);
        else if (type_is_float(cur_ret))
            ir_ret(F, ir_fconst(F, type_ir(cur_ret), 0.0));
        else
            ir_ret(F, ir_const(F, type_ir(cur_ret), 0));
    }
    for (l = labels; l; l = l->next)
        if (!l->defined && !l->local)
            error_at(l->loc, "label '%s' used but not defined", intern_str(l->name));
    if (cgoto_blk) {
        u32 *blks, val;
        F->cur = cgoto_blk;
        if (!nlabel_index) {
            /* "goto *p" in a function that takes the address of none of its labels: wherever p points, it is no
               place in this function, and going there is undefined: the program ends (it was an error, but such
               code is written, in branches that are never run) */
            rt_call("abort", ty_void, ty_int, ir_const(F, IT_I32, 0));
            ir_jmp(F, cgoto_blk);
        } else {
            blks = (u32 *)xmalloc((nlabel_index + 1) * sizeof(u32));
            for (l = labels; l; l = l->next)
                if (l->index)
                    blks[l->index] = l->blk;
            val = ir_load(F, IT_I64, M_64, ir_slot_addr(F, cgoto_slot, 0));
            cgoto_tree(val, blks, 1, nlabel_index);
            free(blks);
        }
    }

    if (cx_fn_parse) {
        /* as it was read, before anything is done to it: cx.c runs this */
        cx_register(F, cx_sgn, cx_nsgn);
        cx_fn_parse = 0;
    }
    if (opt_prof_gen)
        prof_instrument(F);
    else if (opt_prof_use)
        prof_apply(F, O->name);
    lto_asm = 0;
    if (opt_lto && !opt_dump_ir) {
        u32 v;
        for (v = 1; v < F->nins && !lto_asm; v++)
            lto_asm = F->ins[v].op == OP_CALL && (F->ins[v].flags & IF_ASM);
        /* inline assembly lives in this unit's tables, not in the IR: such a function is compiled here and now, and
           the link-time optimiser takes its code as it is. So is a weak definition: an object the optimiser does
           not see (another compiler's, a library) may define the function for real, and the system's linker
           chooses; the optimiser must neither inline the weak body nor drop it. */
        if (s->aflags & AT_WEAK)
            lto_asm = 1;
        if (!lto_asm) {
            if (!def_extern_inline) /* (gnu_inline extern inline: no definition here; calls go to the library's) */
                lto_save(F, O);
            F = const_func;
            return;
        }
    }
    if (opt_syntax_only) {
        F = const_func;
        return;
    }
    if ((opt_target == TARGET_LINUX || cur_fn_dev) && !opt_dump_ir) {
        /* put aside; compiled when something that is kept refers to it */
        u32 sym = F->sym;
        LazyFn *lf = lazy_fn(sym);
        lf->has = 1;
        lf->dev = (u8)(!cur_fn_dev ? 0 : (s->aflags & AT_HOST) && !(s->aflags & AT_GLOBAL) ? 2 : 1);
        lf->kernel = (u8)((s->aflags & AT_GLOBAL) != 0);
        lf->maxntid = s->maxntid;
        lf->cluster = s->cluster;
        lf->maxnreg = s->maxnreg;
        lf->sec = s->section ? (u32)obj_section(O, s->section, SF_ALLOC | SF_EXEC) : SEC_TEXT;
        lf->noemit = (u8)def_extern_inline;
        /* (+4: device code, which has no vector operations) */
        /* (-fPIC: a function that other objects see may be defined again by the program or an object loaded earlier, and
           then theirs is meant, also by the callers beside it here: it is not put in line, unless it is declared inline or
           hidden, or -fno-semantic-interposition says the definition here is the one) */
        if (F->fp & pp_fp_clear)
            F->fp &= (u8)~pp_fp_clear;
        func_stash(F, (s->aflags & (AT_NOINLINE | AT_WEAK) ? 2 : s->aflags & AT_ALWAYS_INLINE ? 1 : s->is_inline && !lf->dev ? 3 :
                       opt_pic && opt_interpose && !s->is_static && !(s->aflags & (AT_HIDDEN | AT_PROTECTED)) && !opt_vis_hidden && !lf->dev ? 2 : 0) +
                          (lf->dev ? 4 : 0) + (lf->dev == 1 ? 8 : 0));
        cur_fn_dev = 0;
        cur_fn_avx = 0;
        cur_fn_avx512 = 0;
        cur_fn_pun = 0;
        opt_dev_parse = 0;
        if (lf->dev == 1) {
            F = const_func; /* its PTX is written at the end of the unit */
            return;
        }
        if (opt_target != TARGET_LINUX || (!s->is_static && !def_extern_inline) || (s->aflags & AT_USED) || lto_asm) {
            if (opt_arch == ARCH_X64 && opt_target == TARGET_LINUX && opt_level >= 2 && !lf->dev && !(s->aflags & AT_USED) && !lto_asm) {
                /* x86-64: at the end of the unit, when every call of each static function is known */
                if (ndefer_gen == capdefer_gen) {
                    capdefer_gen = capdefer_gen ? capdefer_gen * 2 : 64;
                    defer_gen = (u32 *)xrealloc(defer_gen, capdefer_gen * sizeof(u32));
                }
                defer_gen[ndefer_gen++] = sym;
            } else {
                lazy_generate(sym);
            }
        }
        F = const_func;
        return;
    }
    ptx_obj = O;
    opt_run(F);
    if (opt_dump_ir) {
        ir_dump(F);
    } else if (s->is_static && inline_saved(F->sym)) {
        /* small enough to be inlined wherever it is called: code for it is
           generated at the end, and only if something still refers to it */
        if (ndeferred == cap_deferred) {
            cap_deferred = cap_deferred ? cap_deferred * 2 : 64;
            deferred = (u32 *)xrealloc(deferred, cap_deferred * sizeof(u32));
        }
        deferred[ndeferred++] = F->sym;
    } else {
        arm64_gen(F, O);
    }
    F = const_func;
}

/* Generates the deferred functions that turned out to be needed; the rest
   lose their symbols. */
static void emit_deferred(void)
{
    u32 seen[SEC_COUNT], k, sec, left = ndeferred;
    u8 *state; /* by object symbol: 1 deferred, 2 generated */
    if (!ndeferred)
        return;
    state = (u8 *)xmalloc(O->nsyms);
    memset(state, 0, O->nsyms);
    for (k = 0; k < ndeferred; k++)
        state[deferred[k]] = 1;
    memset(seen, 0, sizeof seen);
    for (;;) {
        int more = 0;
        for (sec = 0; sec < SEC_COUNT; sec++) {
            for (; seen[sec] < O->nrel[sec]; seen[sec]++) {
                u32 sym = O->rel[sec][seen[sec]].sym;
                if (sym < O->nsyms && state[sym] == 1) {
                    state[sym] = 2;
                    inline_restore(fn_func, sym);
                    fn_func->name = "(static)";
                    arm64_gen(fn_func, O);
                    more = 1;
                    left--;
                }
            }
        }
        if (!more)
            break;
    }
    for (k = 0; k < ndeferred && left; k++)
        if (state[deferred[k]] == 1)
            O->syms[deferred[k]].sec = SEC_NONE;
    free(state);
    ndeferred = 0;
}

/* C++: generates the functions that templates and lambdas asked for while the last declaration was read. */
static void cxx_flush(void)
{
    int s_c = extern_c, s_anon = anon_ns;
    u32 k;
    if (level || !pend_head)
        goto force;
    extern_c = anon_ns = 0;
    while (pend_head) {
        Pend *p = pend_head;
        pend_head = p->next;
        if (!pend_head)
            pend_tail = &pend_head;
        if (p->msi) {
            /* an instance of a function with a [[mcc::static]] parameter: the body read with the parameter's name
               a constexpr object of the value (func_def binds it) */
            Buf b;
            const char *pn = p->msm->ty->pnames && p->msm->ty->pnames[0] ? intern_str(p->msm->ty->pnames[0]) : "(unnamed)";
            memset(&b, 0, sizeof b);
            buf_put(&b, "in the instance of '", 20);
            buf_put(&b, intern_str(p->msm->s->name), strlen(intern_str(p->msm->s->name)));
            buf_put(&b, "' for ", 6);
            buf_put(&b, pn, strlen(pn));
            buf_put(&b, " = ", 3);
            ms_text(p->msm->ty->params[0], 0, O->sec[SEC_CONST].p + O->syms[p->msi->val].value, &b);
            buf_put(&b, "", 1);
            diag_note = (const char *)b.p;
            ms_cur = p->msi;
            replay(p->msm->body, p->msm->nbody);
            def_extern_inline = 0;
            func_def(p->fn, p->fn->ty, p->msm->loc);
            ms_cur = 0;
            diag_note = 0;
            free(b.p);
        } else if (p->raw) {
            replay(p->raw, p->nraw);
            declaration(1);
        } else if (p->mbody) {
            Hide saved = hide;
            push_scope();
            if (p->t) {
                hide = p->t->hide;
                bind_targs(p->t, &p->ti->args, p->ti->args.n);
                bind(new_sym(p->t->name, SK_TYPEDEF, p->ti->ty));
            }
            cs_bind(p->fn->cls);
            replay(p->mbody, p->nmbody);
            def_extern_inline = 0;
            func_def(p->fn, p->fn->ty, tok.loc);
            pop_scope();
            hide = saved;
        } else if (p->lam) {
            DOp op;
            Type *fty;
            replay(p->lam->params, p->lam->nparams);
            memset(&op, 0, sizeof op);
            param_list(&op);
            fty = type_func(p->fn->ty->base, op.params, op.pnames, op.nparams, 0, 0);
            replay(p->lam->body, p->lam->nbody);
            def_extern_inline = 0;
            func_def(p->fn, fty, tok.loc);
        } else if (!p->ti->spec && !p->ti->ext && !p->fn->defined && !lam_param(p->fn->ty)) {
            Hide saved = hide;
            hide = p->t->hide;
            push_scope();
            bind_targs(p->t, &p->ti->args, p->ti->args.n);
            inst_sym = p->fn;
            replay(p->t->toks, p->t->ntoks);
            declaration(1);
            inst_sym = 0;
            pop_scope();
            hide = saved;
        }
    }
    extern_c = s_c;
    anon_ns = s_anon;
force:
    for (k = 0; k < nforced; k++) {
        u32 sym = sym_obj(forced[k]);
        if (sym < nlazy && lazy[sym].has && !lazy[sym].done && !lazy[sym].noemit && lazy[sym].dev != 1) {
            O->syms[sym].global = 1;
            lazy_generate(sym);
        }
    }
    if (!pend_head && !level)
        nforced = 0;
}

static void top_item(void)
{
    if (accept(T_SEMI))
        return;
    if (tok.kind == KW(KW_ASM)) {
        next();
        asm_statement(1);
        expect(T_SEMI);
        return;
    }
    declaration(1);
    if (opt_cxx || pend_head)
        cxx_flush();
}

void cc_compile(const char *path, Obj *o, int dump_ir)
{
    Sym *s;
    O = o;
    ptx_obj = o;
    opt_obj = o;
    opt_dump_ir = dump_ir;
    nasm_stmts = 0; /* the texts and operand lists of the last file are not reclaimed */
    while (nheld) {
        HeldData *h = &held[--nheld];
        if (h->sym < nheld_of && held_of[h->sym]) {
            held_of[h->sym] = 0;
            free(h->bytes);
            free(h->rel);
        }
    }
    if (opt_target == TARGET_LINUX)
        gas_begin(o);
    if (opt_prof_gen)
        prof_begin(o);
    if (opt_debug)
        dwarf_reset(path);
    arena_reset(&A);
    type_init(&A);
    if (names_cap) {
        memset(idents, 0, names_cap * sizeof(Sym *));
        memset(gsyms, 0, names_cap * sizeof(Sym *));
        memset(tags, 0, names_cap * sizeof(Tag *));
    }
    level = 0;
    scopes[0].syms = 0;
    scopes[0].tags = 0;
    tentatives = 0;
    ncases = 0;
    has_ptok = 0;
    nplay = iplay = 0;
    recording = 0;
    rec_id = 0;
    while (nrec_outer)
        free(rec_outer[--nrec_outer].rec);
    ndeferred = 0;
    if (nlazy)
        memset(lazy, 0, nlazy * sizeof(LazyFn));
    nstrlits = 0;
    if (cap_strlits)
        memset(strlits, 0, cap_strlits * sizeof(StrLit));
    if (!fn_func) {
        fn_func = ir_func_new();
        const_func = ir_func_new();
    }
    ir_func_reset(const_func);
    F = const_func;
    inline_reset();
    ptx_reset();
    nlazy_reset();
    id_complex = intern_cstr("_Complex");
    id_alignas = intern_cstr("_Alignas");
    id_alignas2 = intern_cstr(opt_c23 || opt_cxx ? "alignas" : "_Alignas");
    id_float16 = intern_cstr("_Float16");
    id_bf16 = intern_cstr("__bf16");
    id_real = intern_cstr("__real__");
    id_imag = intern_cstr("__imag__");
    vectypes = 0;
    id_va_start = intern_cstr("__builtin_va_start");
    id_nullptr = intern_cstr("nullptr");
    id_true = intern_cstr("true");
    id_false = intern_cstr("false");
    has_pushback = 0;
    id_va_arg = intern_cstr("__builtin_va_arg");
    id_template = intern_cstr("template");
    id_typename = intern_cstr("typename");
    id_class = intern_cstr("class");
    id_constexpr = intern_cstr("constexpr");
    id_namespace = intern_cstr("namespace");
    id_using = intern_cstr("using");
    id_new = intern_cstr("new");
    id_delete = intern_cstr("delete");
    id_decltype = intern_cstr("decltype");
    id_public = intern_cstr("public");
    id_private = intern_cstr("private");
    id_protected = intern_cstr("protected");
    id_static_cast = intern_cstr("static_cast");
    id_reinterpret_cast = intern_cstr("reinterpret_cast");
    id_const_cast = intern_cstr("const_cast");
    id_noexcept = intern_cstr("noexcept");
    id_throw = intern_cstr("throw");
    id_mcc_unroll = intern_cstr("__mcc_unroll");
    id_mutable = intern_cstr("mutable");
    id_explicit = intern_cstr("explicit");
    id_friend = intern_cstr("friend");
    id_virtual = intern_cstr("virtual");
    id_operator = intern_cstr("operator");
    id_is_same = intern_cstr("__is_same");
    id_main = intern_cstr("main");
    cscopes = 0;
    pend_head = 0;
    pend_tail = &pend_head;
    hide.n = 0;
    extern_c = anon_ns = 0;
    nforced = 0;
    inst_sym = 0;
    inst_rec = rec_resume = 0;
    explicit_inst = spec_fn = has_decl_targs = 0;
    call_pre = 0;
    call_sym = 0;
    inl.on = 0;
    if (ns_cap)
        memset(ns_ids, 0, ns_cap);
    id_va_end = intern_cstr("__builtin_va_end");
    if (opt_arch == ARCH_X64) {
        /* an array of one { unsigned gp_offset, fp_offset; void *overflow_arg_area, *reg_save_area; }, known here
           only by its offsets: so a va_list is passed on as the address of the caller's */
        Field *fl = (Field *)arena_alloc(&A, sizeof(Field));
        memset(fl, 0, sizeof *fl);
        fl->name = intern_cstr("__x");
        fl->ty = type_array(ty_ulong, 3, 1);
        va_list_type = type_record(TY_STRUCT, intern_cstr("__va_list_tag"));
        type_layout(va_list_type, fl, 0, 0);
        bind(new_sym(intern_cstr("__builtin_va_list"), SK_TYPEDEF, type_array(va_list_type, 1, 1)));
    } else if (opt_target == TARGET_LINUX) {
        /* { void *stack, *gr_top, *vr_top; int gr_offs, vr_offs; }, known here only by its offsets */
        Field *fl = (Field *)arena_alloc(&A, sizeof(Field));
        memset(fl, 0, sizeof *fl);
        fl->name = intern_cstr("__x");
        fl->ty = type_array(ty_ulong, 4, 1);
        va_list_type = type_record(TY_STRUCT, intern_cstr("__va_list"));
        type_layout(va_list_type, fl, 0, 0);
        bind(new_sym(intern_cstr("__builtin_va_list"), SK_TYPEDEF, va_list_type));
    } else {
        bind(new_sym(intern_cstr("__builtin_va_list"), SK_TYPEDEF, type_ptr(ty_char)));
    }
    bind(new_sym(intern_cstr("__int128_t"), SK_TYPEDEF, ty_int128));
    bind(new_sym(intern_cstr("__uint128_t"), SK_TYPEDEF, ty_uint128));

    pp_open(path);
    next();
    while (tok.kind != T_EOF)
        top_item();
    for (s = tentatives; s; s = s->tent_next) {
        if (s->defined)
            continue;
        if (!type_complete(s->ty)) {
            if (s->ty->kind == TY_ARRAY && type_complete(s->ty->base))
                s->ty = type_array(s->ty->base, 1, 1);
            else
                error_at(0, "'%s' has an incomplete type", intern_str(s->name));
        }
        if (s->is_static && s->objsym == NOSYM)
            continue; /* unused */
        define_data(s, 0);
    }
    if (opt_static_map)
        ms_map();
    ms_all = 0;
    ms_cur = 0;
    emit_deferred();
    if (opt_cuda && !opt_syntax_only && !opt_dump_ir)
        emit_ptx();
    if (ndefer_gen) {
        /* a static function called from one place only, whose address is used nowhere else, is inlined there
           whatever its size (as clang does), and needs no code of its own */
        u32 k, r, sec, n = O->nsyms, *calls = (u32 *)xmalloc((n + 1) * sizeof(u32));
        u8 *esc = (u8 *)xmalloc(n + 1);
        memset(calls, 0, (n + 1) * sizeof(u32));
        memset(esc, 0, n + 1);
        func_refs(calls, esc, n);
        for (sec = 0; sec < O->nsec; sec++)
            for (r = 0; r < O->nrel[sec]; r++)
                if (O->rel[sec][r].sym < n)
                    esc[O->rel[sec][r].sym] |= 3;
        /* x86-64 host: a static object whose address the unit never uses but to read or write it at a fixed place
           (every function is still as it was read, and the data are written) is in no pointer anywhere: a store
           through a pointer does not change it (opt.c, roots_apart). MCC_NOSTATICPRIV: off. */
        if (!(esc[0] & 4) && !unit_asm && !opt_cuda && !getenv("MCC_NOSTATICPRIV")) {
            u32 np = 0, hk;
            /* (the addresses in data kept back until something refers to it are not relocations yet) */
            for (hk = 0; hk < nheld; hk++)
                for (r = 0; r < held[hk].nrel; r++)
                    if (held[hk].sym < nheld_of && held_of[held[hk].sym] && held[hk].rel[r].sym < n)
                        esc[held[hk].rel[r].sym] |= 2;
            opt_sym_private = (u8 *)xmalloc(n + 1);
            for (k = 0; k < n; k++) {
                opt_sym_private[k] = (u8)(!(esc[k] & 2) && !O->syms[k].global && O->syms[k].kind == 2 && O->syms[k].sec != SEC_UNDEF &&
                                          O->syms[k].sec != SEC_COMMON);
                np += opt_sym_private[k];
                if (opt_sym_private[k] && getenv("MCC_STATICPRIVLOG"))
                    fprintf(stderr, "  %s\n", intern_str(O->syms[k].name));
            }
            opt_sym_private_n = n;
            if (getenv("MCC_STATICPRIVLOG"))
                fprintf(stderr, "static objects no pointer reaches: %lu of %lu symbols\n", (unsigned long)np, (unsigned long)n);
        }
        for (k = 0; k < n && k < nlazy; k++)
            if (calls[k] == 1 && !(esc[k] & 1) && lazy[k].has && !lazy[k].done && !lazy[k].dev && !O->syms[k].global)
                func_once(k);
        free(calls);
        free(esc);
        for (k = 0; k < ndefer_gen; k++)
            if (!lazy[defer_gen[k]].done)
                lazy_generate(defer_gen[k]);
        ndefer_gen = 0;
        free(opt_sym_private);
        opt_sym_private = 0;
        opt_sym_private_n = 0;
    }
    if (opt_target == TARGET_LINUX) {
        u32 k;
        /* the targets of aliases are needed whether or not anything else uses them */
        for (k = 0; k < naliased; k++) {
            Sym *to = aliased[k]->alias < names_cap ? gsyms[aliased[k]->alias] : 0;
            u32 t;
            if (!to)
                die("alias of '%s', which is not declared", intern_str(aliased[k]->alias));
            t = sym_obj(to);
            if (t < nlazy && lazy[t].has && !lazy[t].done)
                lazy_generate(t);
            held_emit(t);
        }
        emit_lazy();
        for (k = 0; k < naliased; k++) {
            ObjSym *a, *t;
            u32 as = sym_obj(aliased[k]), ts = sym_obj(gsyms[aliased[k]->alias]);
            a = &O->syms[as];
            t = &O->syms[ts];
            if (t->sec >= 0xfff0)
                die("alias of '%s', which is not defined here", intern_str(aliased[k]->alias));
            a->sec = t->sec;
            a->value = t->value;
            a->kind = t->kind;
            a->size = t->size;
        }
        gas_end();
    }
    naliased = 0;
    if (opt_prof_gen)
        prof_end();
    if (opt_debug && opt_target == TARGET_LINUX && !opt_dump_ir && !opt_syntax_only && !opt_lto)
        dwarf_finish(O);
    ir_loc = 0;
}


/* px.h - PTX in, for our own ptxas (docs/sass-sm120.md, stage 3): the module as mcc and nvcc write it, parsed
 * into functions of statements with their operands, and the blocks of each function.
 *
 * What is read is PTX 9.x as text: the directives of a module (.version, .target, .address_size), its variables
 * (.global / .shared / .const / .extern / .weak / .common with .align, a type, a name, an array size and
 * initial values), function declarations and definitions (.func / .entry with their .param lists, the
 * performance directives .maxntid / .minnctapersm / .maxnreg / .reqntid / .reqnctapercluster / .noreturn), and
 * in a body .reg / .local / .param declarations, labels, { } scopes, .pragma and statements. A statement is an
 * optional guard (@%p, @!%p), an opcode with its dotted modifiers kept as written, and operands.
 * px_print writes a statement back; tools/pxtool "rt" compares that with the input, which is the test that
 * nothing of a statement is lost. */
#ifndef PX_H
#define PX_H

#include <stddef.h>

typedef unsigned long px_u64; /* LP64 */

enum {
    PX_O_REG = 1, /* a register: its index in the function's table */
    PX_O_IMM,     /* an integer (v) */
    PX_O_FIMM,    /* 0f / 0d: the bits (v), w = 4 or 8 */
    PX_O_SYM,     /* a name: a variable, a label, a function, a parameter; with + offset (off) */
    PX_O_MEM,     /* [ base + off ]: base a register (reg >= 0) or a name (sym), or an integer address */
    PX_O_VEC,     /* { a, b, ... }: n operands that follow this one in the list */
    PX_O_LIST,    /* ( a, b, ... ): the same, for a call's results and arguments */
    PX_O_SREG     /* a special register: %tid.x and the like, as text (sym) */
};

struct px_opnd {
    unsigned char kind;
    unsigned char w;   /* PX_O_FIMM: 4 or 8 */
    unsigned char neg; /* PX_O_REG: written with '!' (a predicate in a setp's or a bra's operands) */
    int reg;           /* PX_O_REG, PX_O_MEM */
    int reg2;          /* PX_O_REG: the predicate of a pair written "%r|%p" (shfl, add with carry out), or -1 */
    int n;             /* PX_O_VEC, PX_O_LIST */
    const char *sym;   /* PX_O_SYM, PX_O_MEM, PX_O_SREG */
    px_u64 v;          /* PX_O_IMM, PX_O_FIMM */
    long off;          /* PX_O_SYM, PX_O_MEM */
    unsigned char hasoff; /* an offset was written, even +0 (2: as "+-8") */
};

enum {
    PX_S_INSN = 1,
    PX_S_LABEL,  /* name */
    PX_S_OPEN,   /* { */
    PX_S_CLOSE,  /* } */
    PX_S_DECL    /* .reg / .local / .param / .pragma / .loc ...: the line as text (name) */
};

struct px_stmt {
    unsigned char kind;
    signed char guard; /* 0 none, 1 @%p, -1 @!%p */
    int greg;          /* the guard's register */
    const char *name;  /* the opcode with its modifiers ("add.s32"), a label, or a declaration's text */
    int op0, nop;      /* operands in the function's list (a vector's members count) */
    int line;
};

/* register kinds, by their .reg type */
enum { PX_R_B8, PX_R_B16, PX_R_B32, PX_R_B64, PX_R_F32, PX_R_F64, PX_R_PRED, PX_R_B128, PX_R_OTHER };
/* (PX_R_B128 is also what instruction selection keeps a vector of four 32-bit values in: four machine
   registers that follow each other, the first a multiple of 4) */

struct px_reg {
    const char *name; /* "%r12" */
    unsigned char kind;
};

struct px_param {
    const char *name;
    const char *type; /* ".u64", ".f32", ".b8" ... */
    unsigned align;   /* 0: the type's */
    unsigned long count; /* array elements, 0: a scalar */
};

struct px_func {
    const char *name;
    unsigned char entry;   /* .entry */
    unsigned char defined; /* has a body */
    unsigned char visible, weak, ext;
    struct px_param *ret, *par;
    int nret, npar;
    /* performance directives (0: not given) */
    unsigned maxntid[3], reqntid[3], minnctapersm, maxnreg;
    const char *attrs; /* the other directives between the head and the body, as text */
    struct px_stmt *st;
    int nst;
    struct px_opnd *op;
    int nop;
    struct px_reg *reg;
    int nreg;
};

struct px_var {
    const char *text; /* the whole declaration as written, to its semicolon */
    const char *name;
    const char *space; /* ".global", ".shared", ".const", ".extern ..." (the linkage words and the space) */
    const char *type;
    unsigned align;
    unsigned long count; /* elements; 0 a scalar */
    unsigned char hasinit;
};

struct px_module {
    const char *version, *target;
    int address_size;
    struct px_func *fn;
    int nfn;
    struct px_var *var;
    int nvar;
    /* (everything is allocated from one arena, freed with the module) */
    void *arena;
};

/* Parses text (n bytes). 0 and *err (a static buffer: "line N: ...") if it is not understood. */
struct px_module *px_parse(const char *text, size_t n, const char **err);

/* Which of the module's variables kernel f may name, one byte each of m->nvar (malloc'd, the caller frees): those f
   names, and all that a function of the module that is not a kernel names (it may be called). A kernel's shared memory
   is the shared ones of these alone, as ptxas has it; with PX_SHALL (or for want of memory, 0) all of them. */
unsigned char *px_vars_used(const struct px_module *m, const struct px_func *f);
void px_free(struct px_module *m);

/* A statement as PTX text (no newline). Returns the length; buf must hold PX_MAXLINE bytes. */
#define PX_MAXLINE 4096
int px_print(const struct px_func *f, const struct px_stmt *s, char *buf);

/* The switches of the environment are asked for in inner loops (4% of the time on ultra's conv kernels went
   into getenv): px_getenv keeps the answer by the address of the name, which is a string literal at every
   call, and the sources that include this read the environment through it. */
#include <stdlib.h>
const char *px_getenv(const char *name);
/* (px_super.c's switches for one compile, ahead of the environment; px_env_gen counts their changes) */
void px_env_set(const char *name, const char *val);
void px_env_clear(void);
extern int px_env_gen;
#ifndef PX_GETENV_ITSELF
#define getenv px_getenv
#endif

#endif

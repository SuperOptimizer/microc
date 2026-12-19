/* px_isel.h - a PTX function as sm_120 instructions with virtual registers (px_isel.c). */
#ifndef PX_ISEL_H
#define PX_ISEL_H

#include "px.h"

#define PX_MAXOPS 24 /* (10 at most are named in the text; the others are the further members of a pack) */
#define PX_MTEXT 200

struct px_mop {
    int v;              /* the virtual register */
    unsigned char def;  /* written by the instruction (2: and that begins a value written by parts; 3: a part, the rest is kept;
                           4: under the instruction's guard, a value that is read under that guard only: nothing of an
                           old one is kept) */
    unsigned char half; /* which 32 bits of a wider register: 1 the upper half of a 64-bit one, 0 to 3 of a vector of four */
};

struct px_minsn {
    char text[PX_MTEXT]; /* "\1" and a digit where operand <digit>'s register is named; empty: only a label's place */
    struct px_mop op[PX_MAXOPS];
    int nop;
    int guard;          /* a virtual predicate register, or -1 */
    unsigned char gneg;
    int label;          /* the label this place is (numbered as target), or -1 */
    int target;         /* a branch's label, or -1: a PTX statement (a label), or from f->nst on one made here */
    unsigned char fall; /* with a target and no guard: the next instruction may run too (WARPSYNC.COLLECTIVE) */
    int stmt;           /* the PTX statement this came from */
};

/* Registers that an operation takes as one vector (a matrix product's fragments): n virtual registers of 32
   bits that px_ra gives machine registers that follow each other, those of g (a 64-bit or four-fold
   register no instruction names). An instruction that names v[0] as the vector has the others as operands
   after those of its text. */
struct px_pack {
    int g, n, v[4];
};

struct px_mfunc {
    const struct px_func *f;
    struct px_pack *pack;
    int npack;
    struct px_minsn *i;
    int ni;
    unsigned char *vkind; /* of each virtual register: PX_R_... (the first f->nreg are PTX's own) */
    int nv;
    int nlab;             /* labels are numbered below this */
    long frame;           /* bytes of local memory (the .local variables), a multiple of 16; R1 is its lowest address */
    unsigned char uses_desc; /* global memory is read or written: UR4/UR5 must hold c[0x0][0x358] */
    unsigned char nselur;    /* block-scaled matrix products: the scale selectors that have a uniform register of their own, */
    unsigned char selur[12]; /* each set once in front of the kernel's first instruction (px_cc): selector k is in px_selur(k) */
    int *phys;            /* px_ra: the machine register of each virtual one (a 64-bit one: the lower), or -1 */
    int nregs;            /* px_ra: registers R0 ... R<nregs-1> are used */
};

/* When set, a statement that is not selected is reported here and selection goes on (for counting what is
   missing): the function px_isel returns is then not complete. */
/* Where the address of a global variable stands in constant bank 4 (8 bytes each, filled in by relocations):
   set to the cubin's own table when the code goes into one (px_cc.c); -1: the variable has no place there.
   0: the variables in the order they are declared. */
extern long (*px_isel_gslot)(const char *name);
/* Where the address of a function that is the driver's (vprintf) stands in constant bank 4, or -1; unset: such
   a call is not selected. */
extern long (*px_isel_xslot)(const char *name);
/* Set: no packs (px_compile tries so when the registers do not suffice with them). */
extern int px_isel_nopack;
/* (selected a second time after the registers or predicates did not suffice: nothing that keeps more alive) */
extern int px_isel_safe;
extern int px_isel_nopweb;
extern int px_isel_noldhoist; /* 1: cl_reorder does not hoist global loads (px_compile's try where the registers did not suffice) */ /* 1: one predicate register for all conditions, as PTX has it (see cl_pweb) */
extern int px_isel_nols, px_isel_lsused, px_isel_lsrmax, px_isel_loopm0;
extern int px_isel_lscut; /* registers the list scheduler keeps below its limit besides (px_compile's stepped tries) */
extern int px_isel_forcesv; /* >= 0: the scheduling order px_isel_schedv gives, whatever the kernel */
extern int px_isel_nocoal, px_isel_ncoal; /* cl_coalesce: not done; registers it made one (summed) */
int px_isel_schedv(const struct px_func *f); /* the order cl_reorder makes (PX_SCHEDV) */
int px_isel_fp8mma(const struct px_func *f); /* it has an fp8 matrix product: the list order, as ptxas (PX_NOLSFP8: not) */
int px_isel_ffma(const struct px_func *f);   /* an f32 multiply-add product from shared memory (list order, stretches over the limit in order 3) */
/* whether conditions get registers of their own (cl_pweb): by default since 2026-12-07 (nwc's weight gradient kernel:
   the guarded loads of its staging steps go ahead of each other only so); PX_NOPWEB: not */
int px_pweb_on(void);
extern int px_isel_nosink, px_isel_sunk; /* (no loop invariants made again; how many were, counted up) */
extern int px_isel_wide, px_isel_widecand; /* (a widened int plus a 64-bit base as IMAD.WIDE; how many such sums there were) */
extern int px_isel_noweb;  /* 1: the registers as selected, not one for every value (see cl_web) */
/* On (nested: on and off in pairs): px_isel keeps the function as selected and cleaned up to its order, and a selection
   of the same function under the same switches but the order's goes on from a copy of it (px_compile, per function).
   PX_PRECHECK=1: each such selection is made in full as well and compared (abort where they differ) */
void px_isel_keep(int on);
/* How far cleanup looks ahead when it orders a straight line (0: 3, or PX_SCHEDVW). px_compile tries a kernel
   with 16 too and keeps that when it puts no more in the frame. */
extern int px_isel_reach;
/* Where a .const variable stands in constant bank 3 when the code goes into a cubin that has placed it (ptxas
   does not keep the order of the declarations); -1 or unset: in the order they are declared. */
extern long (*px_isel_cplace)(const char *name);
/* A function defined in another module of the program (and that module), or 0: asked when a call names one
   that the module itself does not define. */
extern const struct px_func *(*px_isel_find)(const char *name, const struct px_module **m);
extern void (*px_isel_survey)(const struct px_func *f, const struct px_stmt *st, const char *why);

/* 0 and *err (a static buffer naming the statement) when something is not selected yet. */
struct px_mfunc *px_isel(const struct px_module *m, const struct px_func *f, const char **err);
/* the tables kept of the last function (known by its address) forgotten: a new function is begun */
void px_isel_forget(void);
/* whether kernel k uses the module's shared variable v (its shared memory holds only those) */
int px_shared_used(const struct px_module *m, const struct px_func *k, const struct px_var *v);
void px_mfree(struct px_mfunc *o);
/* An instruction as text with virtual register names (V12, V12h, VP3) and "L<statement>" for a branch target;
   b must hold PX_MTEXT + 80 bytes. */
int px_mprint(const struct px_mfunc *o, const struct px_minsn *mi, char *b);

/* px_ra.c: machine registers for the virtual ones. 0 and *err when there are not enough. */
int px_ra(struct px_mfunc *o, const char **err);
void px_ra_forget(void); /* (ra_over forgotten: a new function is begun) */
void px_ra_memo_reset(void); /* (px_ra's kept answers forgotten: px_compile, for each function) */
int px_ra_limit(const struct px_func *f); /* (how many registers px_ra may name) */
/* (not 0: no more registers than this, R0 ... R<n-1>; px_compile's, to try with fewer) */
extern int px_ra_maxreg;
extern int px_ra_nofull;
extern int px_ra_nomincta;
extern int px_ra_noregion; /* (px_ra.c: 1, no region spilling) */
extern int px_ra_s2r;     /* 1: the block's index is kept, not read again where it is read (px_cc tries both) */
int px_mprint_phys(const struct px_mfunc *o, const struct px_minsn *mi, char *b);

/* the uniform register of the k-th scale selector: UR6, UR7 and UR9, which nothing else names, then UR62
   downwards, which px_ra leaves alone then */
#define px_selur(k) ((k) == 0 ? 6 : (k) == 1 ? 7 : (k) == 2 ? 9 : 62 - ((k) - 3))

#endif

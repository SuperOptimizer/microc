/* pgi.h - pg_*.c inside: the kernel flattened (its calls inlined), and the lowering's state */
#ifndef AMD_PGI_H
#define AMD_PGI_H
#include "pg.h"
#include <setjmp.h>
#include <stddef.h>

/* an operand of a flattened statement */
enum { Q_NONE, Q_REG, Q_IMM, Q_FIMM, Q_MEM, Q_VEC, Q_SREG, Q_LAB, Q_SYM };
/* what a name is */
enum { SY_NONE, SY_GLOBAL, SY_SHARED, SY_LOCAL, SY_KPARAM, SY_PVAR, SY_DYNSHARED };
struct qop {
    unsigned char kind;
    unsigned char w;   /* Q_FIMM: 4 or 8 */
    unsigned char neg; /* Q_REG: written !%p */
    int reg, reg2;     /* Q_REG, Q_MEM (base, or -1); reg2: the predicate of "%r|%p" */
    int n;             /* Q_VEC: members, which follow */
    int sk, si;        /* Q_MEM / Q_SYM: the name's kind and index (Q_LAB: si the label) */
    long long v;       /* Q_IMM / Q_FIMM bits; Q_MEM / Q_SYM: the offset */
    const char *s;     /* Q_SREG */
};
struct qst {
    unsigned char kind; /* 1 an instruction, 2 a label (lab) */
    const char *op;
    int guard;          /* a predicate register, or -1 */
    unsigned char gneg;
    int op0, nop;       /* top-level operands: q[op0 ...], members of a vector after it */
    int lab;
    int line;
};
/* a virtual register: PTX's (one per register per inlined call), or the lowering's own */
enum { K_B8, K_B16, K_B32, K_B64, K_F32, K_F64, K_PRED, K_B128, K_F16, K_X };
struct vreg {
    unsigned char kind;
    unsigned char nd; /* dwords */
};
struct pvar { int vreg; unsigned size; }; /* vreg + k: its dword k */

struct pg_ctx {
    const struct gcn_target *t;
    jmp_buf fail;
    char *why;
    /* the modules */
    struct px_module **mod;
    int nmod;
    struct pg_program *prog;      /* (its globals: the table) */
    /* the kernel, flattened */
    const struct px_func *kf;
    const struct px_module *km;
    struct qst *st;
    int nst, cst;
    struct qop *q;
    int nq, cq;
    struct vreg *vr;
    int nvr, cvr;
    struct pvar *pv;
    int npv, cpv;
    int nlab;
    unsigned frame;               /* local memory per thread */
    unsigned lds;                 /* static shared memory */
    unsigned *shoff;              /* the program's shared variables: offset (all modules', by global index) */
    int dynshared;                /* the kernel uses extern shared memory */
    unsigned *koff, *ksize;       /* the kernel's parameters */
    int nkp;
    unsigned kargs;               /* bytes of them */
    /* the lowering: instructions on virtual registers */
    struct gmi *mi;
    int nmi, cmi;
    int *mblk;                    /* each instruction's block (-1: the dispatcher's) */
    unsigned char *mflag;         /* MF_* */
    int curblk;
    int nblk;
    int *bstart;                  /* the first statement of each block */
    int *bsucc;                   /* two successors per block (-1 none) */
    int *rank;                    /* the order the dispatcher looks at the blocks in (reverse postorder): rank[b] */
    int *labblk;                  /* the block of each label */
    int nmlab;                    /* machine labels */
    int nmaskv;                   /* the mask registers: v[PG_VMASK ...] */
    int uses_local, uses_lds;
    int special[16];              /* virtual registers holding tid.xyz, ctaid.xyz ... (-1: not yet) */
    int nptxv;                    /* vregs below this are PTX's (and .param variables'); the rest the lowering's temporaries */
    int lbase;                    /* the vreg of the thread's local memory (-1 none) */
    int spill;                    /* registers may go to memory (a second try, when they did not fit) */
    int sbase;                    /* then: the vreg of their memory, 2048 bytes past its start (-1 none) */
    unsigned sfirst;              /* and its start in the frame */
    int nlit;                     /* literals in the instruction being written */
    int eflag;                    /* MF_* of what is emitted now */
    int sround;                   /* the next scalar temporary */
    int redslot;                  /* 1 + the LDS word of bar.red (0: none yet) */
    int loopdepth;
    unsigned maxntid;
};
/* flags of an instruction */
#define MF_LOOP0 1  /* a loop of the lowering's own begins here (registers live into it stay live to MF_LOOP1) */
#define MF_LOOP1 2
#define MF_KILL 4   /* a pseudo instruction: d[0]'s virtual register is all written from here (nothing of it before is used) */
#define MF_WIDE 8   /* runs with lanes beyond the block's: writes only reserved registers */
#define MF_GUARD 16 /* under a guard: a PTX register it writes keeps its other lanes' values (a use too) */

/* physical registers the lowering reserves */
#define PG_RELOAD 24 /* the vector registers that registers kept in memory are loaded into (pg_ra.c) */
#define PG_VTID 0   /* v0 v1 v2: the work-item ids, as the hardware puts them */
#define PG_VWIDE 3  /* v3 ... v6: temporaries of sequences that run with all lanes (MF_WIDE) */
#define PG_VMASK 7  /* the masks of the blocks, 32 per register */
/* SGPRs */
#define PG_SKARG 0  /* s[0:1] the kernarg segment */
#define PG_SWGID 2  /* s2 s3 s4 the workgroup ids */
#define PG_SEXEC 5  /* the saved EXEC of a guarded instruction */
#define PG_SMASK 6  /* the dispatcher's mask */
#define PG_ST 8     /* s8 ... s39: the lowering's scalar temporaries */
#define PG_SCC 40   /* the carry of add.cc / addc */
#define PG_SAPER 42 /* s[42:43]: the shared aperture (src_shared_base) */
/* (s[44:45]: the assembler's, GCN_SFAR) */
#define PG_SNUM 48

void pg_fail(struct pg_ctx *c, const char *fmt, ...);
void *pg_grow(void *p, int n, int *cap, size_t sz);
int pg_newvreg(struct pg_ctx *c, int kind);
/* pg_flat.c */
void pg_flatten(struct pg_ctx *c);
/* pg_lower.c */
void pg_lower(struct pg_ctx *c);
/* pg_ra.c */
int pg_finish(struct pg_ctx *c, struct pg_kernel *k);
#endif

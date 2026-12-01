/* roles.h - registers read and written by an instruction (roles.c), and
 * data flow over a lifted function (flow.c). */
#ifndef SASS_ROLES_H
#define SASS_ROLES_H
#include "pass.h"
#include "sass.h"

#define SASS_RK_R 0  /* R0..R254 */
#define SASS_RK_UR 1 /* UR0..UR62 */
#define SASS_RK_P 2  /* P0..P6 */
#define SASS_RK_UP 3 /* UP0..UP6 */

struct sass_reg {
    unsigned char kind, n, w; /* w consecutive registers from n */
    unsigned char pos;        /* the first bit of the operand's field (12: the guard; 0: every predicate) */
};

#define SASS_MAXDEF 6
#define SASS_MAXUSE 14
#define SASS_RU_UNSURE 1 /* the lists may be wrong or incomplete */
#define SASS_RU_COND 2   /* guarded: the definitions happen only if the guard holds */
#define SASS_RU_CALL 4
#define SASS_RU_RET 8
#define SASS_RU_EXIT 16
#define SASS_RU_MAYDEF 32 /* the definitions may happen in part: they end no range */

struct sass_ru {
    struct sass_reg def[SASS_MAXDEF + 7], use[SASS_MAXUSE];
    int nd, nu;
    unsigned flags;
};

void sass_roles(const struct sass_insn *in, struct sass_ru *out);

/* a set of registers */
struct sf_set {
    sass_u64 r[4], ur[4];
    unsigned p; /* bits 0..6 P, 8..14 UP */
};

struct sf_flow {
    const struct sp_func *f;
    struct sass_ru *ru;      /* per instruction */
    int *succ;               /* two per instruction, -1: none */
    int *bsync_to, nbs;      /* extra edges of BSYNC: pairs (from, to) */
    struct sf_set *live_out; /* registers wanted after the instruction */
    struct sf_set *def_in;   /* registers written on every path to it */
    int entry_kernel;        /* the section is a kernel: nothing is defined on entry */
    int unsure;              /* instructions whose roles are not known */
};

int sf_build(struct sf_flow *w, const struct sp_func *f);
void sf_free(struct sf_flow *w);
void sf_put(struct sf_set *s, const struct sass_reg *r);
int sf_has(const struct sf_set *s, const struct sass_reg *r);    /* any of r in s */
int sf_hasall(const struct sf_set *s, const struct sass_reg *r); /* all of r in s */

#endif

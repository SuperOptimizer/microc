/* sched.h - scheduling fields by rule (sched.c); the table of what ptxas does is schedtab.c. */
#ifndef SASS_SCHED_H
#define SASS_SCHED_H
#include "pass.h"

/* kinds of use: the register kinds of roles.h (0 R, 1 UR, 2 P, 3 UP), then */
#define SS_T_G 4 /* the instruction's guard */
#define SS_T_W 5 /* a second write of the register */
#define SS_T_A 6 /* a write of a register the producer (here: an earlier instruction) reads */
#define SS_NT 7

/* counts over ptxas's output */
struct ss_stat {
    unsigned char *min; /* [producer class][consumer class][kind]: the smallest sum of stall counts between them */
    unsigned *cnt;      /* how often the pair was seen (0: never) */
    long *n, *nbar, *ndef; /* by class: instructions, those with a barrier of their own, those that write */
};
void ss_stat_init(struct ss_stat *s);
void ss_stat_free(struct ss_stat *s);
/* Adds a lifted function of ptxas's: every producer without a write barrier and each later reader or
 * writer of its register in the same straight line, and every reader and each later writer of its
 * register, when nothing between them waits on a barrier or drains. */
void ss_collect(const struct sp_func *f, struct ss_stat *s);

struct ss_pair {
    unsigned short p, c; /* indices into ss_tab_names */
    unsigned char type, gap;
};
extern const char *const ss_tab_names[];
extern const unsigned char ss_tab_pure[]; /* never seen with a barrier, writes a register */
extern const int ss_tab_nnames;
extern const struct ss_pair ss_tab_pairs[]; /* sorted by p, c, type */
extern const long ss_tab_npairs;

/* Sets the scheduling fields of every instruction of f.  *nstalled (if not 0) grows by the instructions
 * that got a stall count instead of the drain. */
int ss_schedule(struct sp_func *f, long *nstalled);

#endif

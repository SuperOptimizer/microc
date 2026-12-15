/* sched.h - scheduling fields by rule (sched.c); the table of what ptxas does is schedtab.c. */
#ifndef SASS_SCHED_H
#define SASS_SCHED_H
#include "pass.h"
#include "roles.h"
#include <stdio.h>

/* how the second instruction of a pair meets a register of the first (the low bits of a pair's type; the
   rest says which operand and which register of it: sched.c, pair_type) */
#define SS_T_R 0 /* it reads what the first wrote */
#define SS_T_W 1 /* it writes what the first wrote */
#define SS_T_A 2 /* it writes what the first read */

/* counts over ptxas's output; an instruction is its class and mnemonic with modifiers */
struct ss_key {
    char *name;
    long n, nbar, ndef, nctl; /* instances; with a barrier of their own; that write; that are control flow */
    long nwb;                 /* with a write barrier and no read barrier */
    long nwa, nrb;            /* with a write barrier; with a read barrier */
    long hist[16];            /* by stall count */
    long npad;                /* followed by a NOP with stall 15 */
};
struct ss_cpair {
    int p, c; /* keys */
    int type;
    unsigned char min; /* the smallest sum of stall counts between them */
    unsigned cnt;
};
struct ss_stat {
    struct ss_key *key;
    int nkey, keycap, *kh, khcap;
    struct ss_cpair *pair;
    long npair, paircap, *ph, phcap;
};
void ss_stat_init(struct ss_stat *s);
void ss_stat_free(struct ss_stat *s);
/* Adds a lifted function of ptxas's: every producer without a write barrier and each later reader or
 * writer of its register in the same straight line, and every reader and each later writer of its
 * register, when nothing between them waits on a barrier or drains. */
void ss_collect(const struct sp_func *f, struct ss_stat *s);
/* schedtab.c from the counts (which are sorted by this: no ss_collect after it) */
void ss_stat_write(struct ss_stat *s, FILE *o, int nfiles, long ninsn);

struct ss_tkey {
    const char *name;
    unsigned char pure; /* it may get a stall count: writes a register, never seen with a barrier */
    unsigned char full; /* the gap after which its result is there for any reader */
    unsigned char bar;  /* what ptxas gives it: 1 a write barrier every second time or more, 2 a read barrier one
                           time in 10 or more (it reads its operands late: a store, a load from global memory),
                           4 it was seen 20 times or more (the other two mean something), 8 a write barrier and
                           never a read barrier (the former meaning), 16 ptxas lets a NOP with stall count 15
                           follow it one time in 10 or more (arithmetic of doubles), 32 a write barrier one time
                           in 50 or more */
    unsigned char smin; /* the smallest stall count it commonly has (one instance in 50 has that or less) */
};
struct ss_pair {
    int p, c; /* indices into ss_tab_keys */
    unsigned short type;
    unsigned char gap;
};
/* the table in use (ss_tab): sm_120's (schedtab.c) by default, sm_80 / sm_86 / sm_89's (schedtab89.c),
   sm_100 / sm_103's (schedtab103.c) */
extern const struct ss_tkey *ss_tab_keys;
extern int ss_tab_nkeys;
extern const struct ss_pair *ss_tab_pairs; /* sorted by p, c, type */
extern long ss_tab_npairs;
extern int ss_tab_anti; /* the gap between a reader and a writer of its register, for pairs not in the table */
extern const struct ss_tkey ss120_tab_keys[], ss89_tab_keys[], ss103_tab_keys[], ss86_tab_keys[];
extern const int ss120_tab_nkeys, ss89_tab_nkeys, ss103_tab_nkeys, ss120_tab_anti, ss89_tab_anti, ss103_tab_anti, ss86_tab_nkeys, ss86_tab_anti;
extern const struct ss_pair ss120_tab_pairs[], ss89_tab_pairs[], ss103_tab_pairs[], ss86_tab_pairs[];
extern const long ss120_tab_npairs, ss89_tab_npairs, ss103_tab_npairs, ss86_tab_npairs;
/* the table for sm (as sass_tab: 120, 80 / 86 / 89, or 100..109); returns the one before (120, 89 or 103) */
int ss_tab(int sm);
/* the names ss_stat_write gives the arrays it writes: "ss120" (the default), "ss89" or "ss103" */
extern const char *ss_stat_pre;

/* Sets the scheduling fields of every instruction of f.  *nstalled (if not 0) grows by the instructions
 * that got a stall count instead of the drain. */
int ss_schedule(struct sp_func *f, long *nstalled);
/* The same for n instructions outside a cubin; tgt[i]: the index of the instruction i branches to, or -1. */
/* For a pass that orders instructions before they are scheduled: how many cycles r should issue behind p
   because it reads a register p writes; 0 if it reads none.  Only the shapes of the two and which operand
   of r names which register of p's result matter (the other registers may be any, different ones).
   *kind (may be 0) says what the number is:
     SS_K_COUNTED  p's result comes after a fixed time and ss_schedule will put that many cycles of stall
                   counts between the two: the table's smallest for the pair, or p's longest if the pair
                   was never seen (15 if r is no arithmetic);
     SS_K_BARRIER  p's result comes when it comes (a load, MUFU, S2R, a conversion, SHFL, ATOM): r will wait
                   for a barrier, however far it is.  The number is 20, a guess: no latency of a load
                   was measured (13 more cycles behind every LDL of one kernel cost nothing, so it is 15
                   or more there), and ptxas's own distances say only when it chose to wait;
     SS_K_DRAIN    p drains (control flow, arithmetic of doubles, a shape not known): nothing overlaps
                   with it, the number is 1. */
#define SS_K_COUNTED 0
#define SS_K_BARRIER 1
#define SS_K_DRAIN 2
int ss_gap_insn(const struct sass_insn *p, const struct sass_insn *r, int *kind);
/* The same in two steps, for a caller that asks about many pairs of the same instructions: what ss_gap_insn
   works out of each one (ss_gap_prep, once an instruction), and the pair's gap from that. */
struct ss_gi {
    struct sass_ru ru;
    int ok, key, what, ctl, grp, mma, how;
};
void ss_gap_prep(const struct sass_insn *in, struct ss_gi *g);
int ss_gap_seen(const struct ss_gi *p, const struct ss_gi *r); /* the table's gap for the pair, -1 none, 0 not a pair */
/* hazard.c: the static check of a scheduled function's scoreboard and stall counts; the violations found, each on
   log (if not 0) as "hazard NAME ..." */
int ss_hazard(const struct sp_func *f, FILE *log, const char *name);
int ss_gap_pair(const struct ss_gi *p, const struct ss_gi *r, int *kind);

/* The scoreboard: -1 (as set here) it is used unless SASS_SCHED_NOBAR is in the environment,
   0 never, 1 always.  For a caller that wants its choice not to depend on the environment. */
extern int ss_sched_bar;
int ss_schedule_insns(struct sass_insn *in, const int *tgt, int n, long *nstalled);
/* set: the scheduler weighs a candidate for px_cc's picks, with the rules that came after the picks were tuned left out (sched.c) */
extern int ss_pick;

#endif

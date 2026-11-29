/* sched.h - scheduling fields by rule (sched.c); the table of what ptxas does is schedtab.c. */
#ifndef SASS_SCHED_H
#define SASS_SCHED_H
#include "pass.h"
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
    long nwb;                 /* with a write barrier */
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
    unsigned char bar;  /* it may hold a write barrier until its result is there (a load, S2R, MUFU ...) */
};
struct ss_pair {
    int p, c; /* indices into ss_tab_keys */
    unsigned short type;
    unsigned char gap;
};
extern const struct ss_tkey ss_tab_keys[];
extern const int ss_tab_nkeys;
extern const struct ss_pair ss_tab_pairs[]; /* sorted by p, c, type */
extern const long ss_tab_npairs;
extern const int ss_tab_anti; /* the gap between a reader and a writer of its register, for pairs not in the table */

/* Sets the scheduling fields of every instruction of f.  *nstalled (if not 0) grows by the instructions
 * that got a stall count instead of the drain. */
int ss_schedule(struct sp_func *f, long *nstalled);
/* The same for n instructions outside a cubin; tgt[i]: the index of the instruction i branches to, or -1. */
int ss_schedule_insns(struct sass_insn *in, const int *tgt, int n, long *nstalled);

#endif

/* sched.c - the scheduling fields of a function, set by rule (docs/sass-sm120.md, section 4c).
 *
 * What is known to be right on the device: an instruction with stall 0 and the yield form ("drain") lets
 * nothing issue behind it until it has completed, so a function of only such instructions needs no
 * analysis; ptxas -O0 writes exactly that.  It costs time: one instruction per round trip of the pipeline.
 *
 * ss_schedule keeps the drain on every instruction that is not plain arithmetic (loads, stores, control,
 * anything that takes a barrier anywhere in ptxas's output) and gives the others stall counts, so that a
 * value's reader issues no sooner after its producer than ptxas has ever let that pair of instructions
 * follow each other without a barrier wait in between (schedtab.c, collected by ss_collect from ptxas's
 * cubins).  The same for a second writer of a register, and for a writer of a register an earlier
 * instruction reads.  A pair ptxas never showed ends the run of counted instructions: its last one gets
 * the stall that lets every result of the run have its full latency.  Reuse flags are never set.  With
 * SASS_SCHED_BAR, loads and the like get a write barrier and what uses their result waits on it, so that
 * they overlap; that is not right yet (it faults on ufsm) and is off by default.
 *
 * An instruction is known here by its class, its mnemonic with all modifiers and the shape of its
 * operands (key_text).
 *
 * The gap between a producer and a reader is the sum of the stall counts from the producer up to the
 * instruction before the reader (section 4, measured). */
#include "sched.h"
#include "roles.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NSLOT 1024 /* kind * 256 + number */
#define NPEND 3    /* producers (readers) of one register that are followed */

static int is_control(const struct sass_insn *in, const struct sass_ru *ru)
{
    static const char *const names[] = {"BRA", "BRX", "JMX", "JMP", "CALL", "RET", "EXIT", "BSSY", "BSYNC", "BREAK",
                                        "WARPSYNC", "BPT", "KILL", "YIELD", "NOP", "BAR", "DEPBAR", "MEMBAR",
                                        "ENDCOLLECTIVE", "PEXIT", "RTT", "TRAP", "SAM", "RAM", "PRET", "PCNT",
                                        "PBK", "PLONGJMP", "ERRBAR", 0};
    const char *n;
    int i;
    if (in->cls < 0) return 1;
    if (ru->flags & (SASS_RU_UNSURE | SASS_RU_CALL | SASS_RU_RET | SASS_RU_EXIT)) return 1;
    if (sp_rel_field(in) >= 0) return 1;
    n = sass_classes[in->cls].name;
    for (i = 0; names[i]; i++)
        if (!strncmp(n, names[i], strlen(names[i]))) return 1;
    return 0;
}

static int slot_of(const struct sass_reg *r, int k) { return r->kind * 256 + ((r->n + k) & 255); }

/* What a pair is about, as one number: the operand of the second instruction that meets the register
   (the first bit of its field; 12 is the guard), which register of that operand (k: the upper half of a
   64-bit one is 1), which register of the first instruction's result or operand (pk), and the relation
   (SS_T_R a read of what the first wrote, SS_T_W a second write, SS_T_A a write of what the first read).
   The latency differs by all of these: the upper half of a wide product is later than the lower, a
   multiplier's addend is read later than its factors. */
static int pair_type(int rel, const struct sass_reg *r, int k, int pk)
{
    return rel | (k & 3) << 2 | (pk & 3) << 4 | (int)r->pos << 6;
}

/* What an instruction is known by: its class, its mnemonic with all modifiers, and its operands with the
   register numbers and constants taken out ("IMAD_224_0 IMAD R, R, #, RZ", "CS2R_805 CS2R R, SRZ"): the
   latency depends on the modifiers (a 64-bit compare) and on what an operand is (RZ as the addend of a
   multiplication, the special register read). */
static int is_word(int c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; }

static void key_text(const struct sass_insn *in, char *b)
{
    char t[300];
    const char *p = t;
    size_t n = strlen(sass_classes[in->cls].name);
    sass_print(in, 0, t);
    if (*p == '@') {
        while (*p && *p != ' ') p++;
        while (*p == ' ') p++;
    }
    memcpy(b, sass_classes[in->cls].name, n);
    b[n++] = ' ';
    while (*p && *p != ' ' && n < 200) b[n++] = *p++; /* the mnemonic as it is */
    while (*p && n < 380) {
        int start = !is_word((unsigned char)p[-1]) && p[-1] != '.';
        if (start && (p[0] == 'R' || p[0] == 'P' || p[0] == 'B' || (p[0] == 'U' && (p[1] == 'R' || p[1] == 'P')))) {
            const char *q = p + (p[0] == 'U' ? 2 : 1);
            if (*q >= '0' && *q <= '9') {
                while (*q >= '0' && *q <= '9') q++;
                if (!is_word((unsigned char)*q)) {
                    b[n++] = p[0];
                    if (p[0] == 'U') b[n++] = p[1];
                    p = q;
                    if (!strncmp(p, ".reuse", 6)) p += 6;
                    continue;
                }
            }
        }
        if (start && *p >= '0' && *p <= '9') {
            /* a constant: hexadecimal, decimal or floating */
            if (p[0] == '0' && p[1] == 'x') {
                p += 2;
                while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f')) p++;
            } else {
                while ((*p >= '0' && *p <= '9') || *p == '.' || ((*p == 'e') && (p[1] == '+' || p[1] == '-' || (p[1] >= '0' && p[1] <= '9'))) ||
                       ((*p == '+' || *p == '-') && p[-1] == 'e'))
                    p++;
            }
            b[n++] = '#';
            continue;
        }
        if (!strncmp(p, ".reuse", 6)) {
            p += 6;
            continue;
        }
        b[n++] = *p++;
    }
    b[n] = 0;
}

static unsigned long hash_str(const char *s)
{
    unsigned long h = 1469598103u;
    while (*s) h = (h ^ (unsigned char)*s++) * 16777619u;
    return h;
}

/* ---- what ptxas does ---- */

void ss_stat_init(struct ss_stat *s)
{
    memset(s, 0, sizeof *s);
    s->khcap = 1 << 16;
    s->kh = (int *)malloc((size_t)s->khcap * sizeof(int));
    memset(s->kh, 0xff, (size_t)s->khcap * sizeof(int));
    s->phcap = 1 << 20;
    s->ph = (long *)malloc((size_t)s->phcap * sizeof(long));
    memset(s->ph, 0xff, (size_t)s->phcap * sizeof(long));
}

void ss_stat_free(struct ss_stat *s)
{
    int i;
    for (i = 0; i < s->nkey; i++) free(s->key[i].name);
    free(s->key);
    free(s->kh);
    free(s->pair);
    free(s->ph);
}

static int key_id(struct ss_stat *s, const char *name)
{
    unsigned long h = hash_str(name) & (unsigned long)(s->khcap - 1);
    while (s->kh[h] >= 0) {
        if (!strcmp(s->key[s->kh[h]].name, name)) return s->kh[h];
        h = (h + 1) & (unsigned long)(s->khcap - 1);
    }
    if (s->nkey * 2 >= s->khcap) return -1; /* (far more slots than there are names) */
    if (s->nkey == s->keycap) {
        s->keycap = s->keycap * 2 + 256;
        s->key = (struct ss_key *)realloc(s->key, (size_t)s->keycap * sizeof *s->key);
    }
    memset(&s->key[s->nkey], 0, sizeof *s->key);
    s->key[s->nkey].name = (char *)malloc(strlen(name) + 1);
    strcpy(s->key[s->nkey].name, name);
    s->kh[h] = s->nkey;
    return s->nkey++;
}

static unsigned long pair_hash(int p, int c, int type)
{
    return (unsigned long)p * 1000003u + (unsigned long)c * 7919u + (unsigned long)type;
}

static void rec(struct ss_stat *s, int p, int c, int type, long gap)
{
    unsigned long h;
    long i;
    if (gap < 0 || p < 0 || c < 0) return;
    if (gap > 250) gap = 250;
    if (s->npair * 2 >= s->phcap) {
        long *nh, j, ncap = s->phcap * 2;
        nh = (long *)malloc((size_t)ncap * sizeof(long));
        memset(nh, 0xff, (size_t)ncap * sizeof(long));
        for (j = 0; j < s->npair; j++) {
            h = pair_hash(s->pair[j].p, s->pair[j].c, s->pair[j].type) & (unsigned long)(ncap - 1);
            while (nh[h] >= 0) h = (h + 1) & (unsigned long)(ncap - 1);
            nh[h] = j;
        }
        free(s->ph);
        s->ph = nh;
        s->phcap = ncap;
    }
    h = pair_hash(p, c, type) & (unsigned long)(s->phcap - 1);
    while ((i = s->ph[h]) >= 0) {
        struct ss_cpair *q = &s->pair[i];
        if (q->p == p && q->c == c && q->type == type) {
            if (gap < q->min) q->min = (unsigned char)gap;
            q->cnt++;
            return;
        }
        h = (h + 1) & (unsigned long)(s->phcap - 1);
    }
    if (s->npair == s->paircap) {
        s->paircap = s->paircap * 2 + 4096;
        s->pair = (struct ss_cpair *)realloc(s->pair, (size_t)s->paircap * sizeof *s->pair);
    }
    s->pair[s->npair].p = p;
    s->pair[s->npair].c = c;
    s->pair[s->npair].type = type;
    s->pair[s->npair].min = (unsigned char)gap;
    s->pair[s->npair].cnt = 1;
    s->ph[h] = s->npair++;
}

void ss_collect(const struct sp_func *f, struct ss_stat *s)
{
    int *prod = (int *)malloc(NSLOT * sizeof(int));
    unsigned char *pk = (unsigned char *)calloc(NSLOT, 1), *rk = (unsigned char *)calloc(NSLOT * NPEND, 1);
    int *rdr = (int *)malloc(NSLOT * NPEND * sizeof(int)); /* the last readers of each register */
    long *tp = (long *)malloc(NSLOT * sizeof(long)), t = 0;
    long *tin = (long *)malloc(((size_t)f->n + 1) * sizeof(long)); /* when each instruction issued */
    int *kid = (int *)malloc(((size_t)f->n + 1) * sizeof(int));
    char *label = (char *)calloc((size_t)f->n + 1, 1);
    char kb[400];
    int i, j, k, u, reset = 1;
    for (i = 0; i < f->n; i++) {
        if (f->v[i].tgt >= 0 && f->v[i].tgt < f->n) label[f->v[i].tgt] = 1;
        if (f->v[i].in.cls >= 0 && (!strncmp(sass_classes[f->v[i].in.cls].name, "BRX", 3) || !strncmp(sass_classes[f->v[i].in.cls].name, "JMX", 3))) {
            /* targets in a table: not followed here */
            free(prod); free(tp); free(label); free(rdr); free(tin); free(kid); free(pk); free(rk);
            return;
        }
    }
    for (j = 0; j < f->n; j++) {
        const struct sass_insn *in = &f->v[j].in;
        struct sass_ru ru;
        int ctl;
        if (reset || label[j]) {
            for (i = 0; i < NSLOT; i++) prod[i] = -1;
            for (i = 0; i < NSLOT * NPEND; i++) rdr[i] = -1;
            reset = 0;
        }
        tin[j] = t;
        kid[j] = -1;
        if (in->cls < 0) {
            reset = 1;
            continue;
        }
        sass_roles(in, &ru);
        ctl = is_control(in, &ru);
        key_text(in, kb);
        kid[j] = key_id(s, kb);
        if (kid[j] < 0) {
            reset = 1;
            continue;
        }
        s->key[kid[j]].n++;
        if (in->wbar != 7 || in->rbar != 7) s->key[kid[j]].nbar++;
        if (in->wbar != 7 && in->rbar == 7) s->key[kid[j]].nwb++;
        if (ru.nd) s->key[kid[j]].ndef++;
        if (ctl) s->key[kid[j]].nctl++;
        if (in->wait) {
            /* it waits for a barrier: the time that passes is not in the stall counts */
            for (i = 0; i < NSLOT; i++) prod[i] = -1;
            for (i = 0; i < NSLOT * NPEND; i++) rdr[i] = -1;
        } else if (!(ru.flags & SASS_RU_UNSURE)) {
            for (u = 0; u < ru.nu; u++)
                for (k = 0; k < ru.use[u].w; k++) {
                    int sl = slot_of(&ru.use[u], k);
                    if (prod[sl] >= 0) rec(s, kid[prod[sl]], kid[j], pair_type(SS_T_R, &ru.use[u], k, pk[sl]), t - tp[sl]);
                }
            for (u = 0; u < ru.nd; u++)
                for (k = 0; k < ru.def[u].w; k++) {
                    int sl = slot_of(&ru.def[u], k);
                    if (prod[sl] >= 0) rec(s, kid[prod[sl]], kid[j], pair_type(SS_T_W, &ru.def[u], k, pk[sl]), t - tp[sl]);
                    for (i = 0; i < NPEND; i++)
                        if (rdr[sl * NPEND + i] >= 0)
                            rec(s, kid[rdr[sl * NPEND + i]], kid[j], pair_type(SS_T_A, &ru.def[u], k, rk[sl * NPEND + i]), t - tin[rdr[sl * NPEND + i]]);
                }
        }
        if (ctl || (ru.flags & SASS_RU_UNSURE) || in->stall == 0) {
            reset = 1;
        } else {
            for (u = 0; u < ru.nd; u++)
                for (k = 0; k < ru.def[u].w; k++) {
                    int sl = slot_of(&ru.def[u], k);
                    if (in->wbar != 7) {
                        prod[sl] = -1;
                    } else {
                        prod[sl] = j;
                        pk[sl] = (unsigned char)k;
                        tp[sl] = t;
                    }
                }
            for (u = 0; u < ru.nu; u++)
                for (k = 0; k < ru.use[u].w; k++) {
                    int sl = slot_of(&ru.use[u], k);
                    if (rdr[sl * NPEND] == j) continue;
                    for (i = NPEND - 1; i > 0; i--) {
                        rdr[sl * NPEND + i] = rdr[sl * NPEND + i - 1];
                        rk[sl * NPEND + i] = rk[sl * NPEND + i - 1];
                    }
                    rdr[sl * NPEND] = j;
                    rk[sl * NPEND] = (unsigned char)k;
                }
        }
        t += in->stall;
    }
    free(prod);
    free(tp);
    free(label);
    free(rdr);
    free(tin);
    free(kid);
    free(pk);
    free(rk);
}

static int cmp_pair(const void *a, const void *b)
{
    const struct ss_cpair *x = (const struct ss_cpair *)a, *y = (const struct ss_cpair *)b;
    if (x->p != y->p) return x->p < y->p ? -1 : 1;
    if (x->c != y->c) return x->c < y->c ? -1 : 1;
    return x->type < y->type ? -1 : x->type > y->type;
}

void ss_stat_write(struct ss_stat *s, FILE *o, int nfiles, long ninsn)
{
    int a;
    long q, npairs = 0;
    int *full = (int *)calloc((size_t)s->nkey + 1, sizeof(int));
    double *tot = (double *)calloc(((size_t)s->nkey + 1) * 4, sizeof(double)); /* by key and register of the result */
    int *nwell = (int *)calloc(((size_t)s->nkey + 1) * 4, sizeof(int));
    qsort(s->pair, (size_t)s->npair, sizeof *s->pair, cmp_pair);
    free(s->ph); /* (the order is gone: no more counting) */
    s->ph = 0;
    /* the full latency of an instruction: the largest of its gaps to readers, over the pairs seen often
       enough (30 times, and one in 200 of the readers of that register of its result: the upper half of
       a 64-bit result is read less often and is later) for the smallest gap seen to be the gap needed
       and not the distance of an idiom */
    for (q = 0; q < s->npair; q++)
        if ((s->pair[q].type & 3) == SS_T_R) tot[s->pair[q].p * 4 + (s->pair[q].type >> 4 & 3)] += s->pair[q].cnt;
    for (q = 0; q < s->npair; q++) {
        const struct ss_cpair *p = &s->pair[q];
        if ((p->type & 3) == SS_T_R && p->cnt >= 30) {
            nwell[p->p * 4 + (p->type >> 4 & 3)]++;
            if (p->cnt >= tot[p->p * 4 + (p->type >> 4 & 3)] / 200 && p->min > full[p->p]) full[p->p] = p->min;
        }
    }
    /* That is only as good as the readers seen: stores read late, and a result that is mostly stored
       looks faster than it is (CS2R: 5 by its stores, 7 where an ISETP reads it).  So an instruction is
       counted only if every register of its result that is read at all has 3 kinds of reader seen often. */
    for (a = 0; a < s->nkey; a++)
        for (q = 0; q < 4; q++)
            if (tot[a * 4 + q] > 0 && nwell[a * 4 + q] < 3) full[a] = 0;
    fprintf(o, "/* schedtab.c - what ptxas does between a producer and a reader, by instruction.\n"
               " * Written by `sasstool lat` from %d cubins of ptxas (%ld instructions); see sched.h. */\n"
               "#include \"sched.h\"\n\nconst struct ss_tkey ss_tab_keys[] = {\n", nfiles, ninsn);
    for (a = 0; a < s->nkey; a++) {
        const struct ss_key *k = &s->key[a];
        /* counted: it writes a register, never has a barrier, is no control flow or tensor operation */
        int pure = k->n >= 20 && k->nbar == 0 && k->ndef == k->n && k->nctl == 0 && !strstr(k->name, "MMA") && full[a] > 0 && full[a] <= 15;
        /* barred: ptxas gives it a write barrier (and never a read barrier) at least every second time; it
           writes a register and no memory */
        const char *mn = strchr(k->name, ' ') + 1;
        int bar = k->nwb >= 20 && k->nwb * 2 >= k->n && k->nbar == k->nwb && k->ndef == k->n && k->nctl == 0 &&
                  strncmp(mn, "ATOM", 4) && strncmp(mn, "RED", 3) && strncmp(mn, "ST", 2) && strncmp(mn, "TEX", 3) &&
                  strncmp(mn, "TLD", 3) && !strstr(mn, "MMA");
        fprintf(o, "    {\"%s\", %d, %d, %d},\n", k->name, pure, full[a] > 255 ? 255 : full[a], bar);
    }
    fprintf(o, "};\nconst int ss_tab_nkeys = %d;\nconst struct ss_pair ss_tab_pairs[] = {\n", s->nkey);
    for (q = 0; q < s->npair; q++) {
        const struct ss_cpair *p = &s->pair[q];
        fprintf(o, "{%d,%d,%d,%d},%s", p->p, p->c, p->type, p->min, ++npairs % 8 ? "" : "\n");
    }
    fprintf(o, "\n};\nconst long ss_tab_npairs = %ld;\n", npairs);
    free(full);
    free(tot);
    free(nwell);
}

/* ---- the table ---- */

static int *th; /* names of ss_tab_keys, hashed */
static int thcap;

static void tab_init(void)
{
    int i;
    if (th) return;
    thcap = 1 << 14;
    while (thcap < ss_tab_nkeys * 2) thcap *= 2;
    th = (int *)malloc((size_t)thcap * sizeof(int));
    memset(th, 0xff, (size_t)thcap * sizeof(int));
    for (i = 0; i < ss_tab_nkeys; i++) {
        unsigned long h = hash_str(ss_tab_keys[i].name) & (unsigned long)(thcap - 1);
        while (th[h] >= 0) h = (h + 1) & (unsigned long)(thcap - 1);
        th[h] = i;
    }
}

static int tab_key(const struct sass_insn *in)
{
    char kb[400];
    unsigned long h;
    key_text(in, kb);
    h = hash_str(kb) & (unsigned long)(thcap - 1);
    while (th[h] >= 0) {
        if (!strcmp(ss_tab_keys[th[h]].name, kb)) return th[h];
        h = (h + 1) & (unsigned long)(thcap - 1);
    }
    return -1;
}

/* the smallest gap ptxas left between producer p and a use of kind type in c; -1: never seen */
static int gap_of(int p, int c, int type)
{
    long lo = 0, hi = ss_tab_npairs - 1;
    if (p < 0 || c < 0) return -1;
    while (lo <= hi) {
        long mid = (lo + hi) / 2;
        const struct ss_pair *q = &ss_tab_pairs[mid];
        if (q->p != p) {
            if (q->p < p) lo = mid + 1; else hi = mid - 1;
        } else if (q->c != c) {
            if (q->c < c) lo = mid + 1; else hi = mid - 1;
        } else if (q->type != type) {
            if (q->type < type) lo = mid + 1; else hi = mid - 1;
        } else {
            return q->gap;
        }
    }
    return -1;
}

/* ---- the scheduler ---- */

struct pend {
    int key[NPEND]; /* producers */
    long t[NPEND];
    unsigned char pk[NPEND];
    int n;
    int rkey[NPEND]; /* readers */
    long rt[NPEND];
    unsigned char rk[NPEND];
    int rn, rmany;
};

int ss_schedule(struct sp_func *f, long *nstalled)
{
    struct pend *pd;
    long t = 0, ns = 0, tmax = 0, rlo = 0, rhi = 0x7fffffff;
    int i, j, k, u, live = 0 /* a run of counted instructions is open */;
    signed char bar_of[NSLOT]; /* the barrier a register's producer holds, -1: none */
    unsigned pending = 0;      /* barriers held by something not yet waited for */
    long bar_age[6];
    int nobar = getenv("SASS_SCHED_BAR") == 0 /* barriers only when asked for: not right yet on ufsm */, last_bar = -1 /* the barrier the instruction before set */;

    tab_init();
    {
        /* SASS_SCHED_RANGE=lo:hi: only instructions lo .. hi-1 of each function may get stall counts (to
           find the one that breaks something) */
        const char *e = getenv("SASS_SCHED_RANGE");
        if (e) sscanf(e, "%ld:%ld", &rlo, &rhi);
    }
    for (j = 0; j < f->n; j++) {
        struct sass_insn *in = &f->v[j].in;
        if (in->cls < 0) continue;
        in->pm = 0;
        in->wbar = 7;
        in->rbar = 7;
        in->wait = 0;
        in->ex = 0;
        in->stall = 0;
        in->noyield = 0;
    }
    /* Nothing is done at a label.  Every branch drains and the run of counted instructions in front of it
       is closed, so control that arrives by a branch finds nothing in flight; the stall counts are made
       for the path that falls into the label, where something may be. */
    pd = (struct pend *)calloc(NSLOT, sizeof *pd);
    memset(bar_of, -1, sizeof bar_of);
    for (i = 0; i < 6; i++) bar_age[i] = 0;
    for (j = 0; j < f->n; j++) {
        struct sass_insn *in = &f->v[j].in;
        struct sass_ru ru;
        int isp = 0, isb = 0, force = 0, key = -1;
        unsigned w = 0;
        long need = 0;
        if (in->cls >= 0) {
            sass_roles(in, &ru);
            key = tab_key(in);
            isp = key >= 0 && ss_tab_keys[key].pure && !is_control(in, &ru) && j >= rlo && j < rhi;
            isb = !nobar && key >= 0 && ss_tab_keys[key].bar && !is_control(in, &ru) && j >= rlo && j < rhi;
        } else {
            memset(&ru, 0, sizeof ru);
            force = 1;
        }
        if (live && !force) {
            for (u = 0; u < ru.nu && !force; u++)
                for (k = 0; k < ru.use[u].w && !force; k++) {
                    const struct pend *q = &pd[slot_of(&ru.use[u], k)];
                    for (i = 0; i < q->n; i++) {
                        int g = gap_of(q->key[i], key, pair_type(SS_T_R, &ru.use[u], k, q->pk[i]));
                        if (g < 0) force = 1;
                        else if (q->t[i] + g - t > need) need = q->t[i] + g - t;
                    }
                }
            for (u = 0; u < ru.nd && !force; u++)
                for (k = 0; k < ru.def[u].w && !force; k++) {
                    const struct pend *q = &pd[slot_of(&ru.def[u], k)];
                    for (i = 0; i < q->n; i++) {
                        int g = gap_of(q->key[i], key, pair_type(SS_T_W, &ru.def[u], k, q->pk[i]));
                        if (g < 0) force = 1;
                        else if (q->t[i] + g - t > need) need = q->t[i] + g - t;
                    }
                    /* those that read the register must have done so */
                    if (q->rmany) force = 1;
                    for (i = 0; i < q->rn; i++) {
                        int g = gap_of(q->rkey[i], key, pair_type(SS_T_A, &ru.def[u], k, q->rk[i]));
                        if (g < 0) force = 1;
                        else if (q->rt[i] + g - t > need) need = q->rt[i] + g - t;
                    }
                }
            if (!force && need > 0) {
                /* (a run is open: the instruction before is a counted one) */
                struct sass_insn *b = &f->v[j - 1].in;
                if (b->stall + need > 15) {
                    force = 1;
                } else {
                    b->stall += (unsigned)need;
                    t += need;
                }
            }
        }
        /* Barriers: what reads or writes a register whose producer holds one waits for it; what ends a
           run, and everything that is neither counted nor barred (stores, control), waits for all that
           are held.  A barrier that has been waited for holds nothing any more. */
        if (in->cls >= 0) {
            for (u = 0; u < ru.nu; u++)
                for (k = 0; k < ru.use[u].w; k++)
                    if (bar_of[slot_of(&ru.use[u], k)] >= 0) w |= 1u << bar_of[slot_of(&ru.use[u], k)];
            for (u = 0; u < ru.nd; u++)
                for (k = 0; k < ru.def[u].w; k++)
                    if (bar_of[slot_of(&ru.def[u], k)] >= 0) w |= 1u << bar_of[slot_of(&ru.def[u], k)];
        }
        if (force || !(isp || isb)) w |= pending;
        if (isb && !(~(pending & ~w) & 63)) {
            /* all six are held: the oldest is waited for and taken */
            int o = 0;
            for (i = 1; i < 6; i++)
                if (bar_age[i] < bar_age[o]) o = i;
            w |= 1u << o;
        }
        if (w && in->cls >= 0) {
            in->wait = w;
            for (i = 0; i < NSLOT; i++)
                if (bar_of[i] >= 0 && (w >> bar_of[i]) & 1) bar_of[i] = -1;
            pending &= ~w;
            /* (a barrier set with stall 1 and waited for by the very next instruction is reported not to
               hold: blackwell-isa's measurement, not repeated here; 2 costs little) */
            if (last_bar >= 0 && (w >> last_bar) & 1 && f->v[j - 1].in.stall == 1) {
                f->v[j - 1].in.stall = 2;
                t += 1;
            }
        }
        last_bar = -1;
        if (live && (force || !(isp || isb))) {
            /* the run ends here: every result of it is waited for in full (what a drain waits for beyond
               the instruction that has it is not relied on) */
            struct sass_insn *b = &f->v[j - 1].in;
            if (tmax > t) {
                long s = (long)b->stall + (tmax - t);
                b->stall = s > 15 ? 15 : (unsigned)s; /* (a full latency is 15 at most) */
            }
            memset(pd, 0, NSLOT * sizeof *pd);
            live = 0;
        }
        if (!(isp || isb)) continue;
        in->stall = 1;
        ns++;
        if (isb) {
            int b = 0;
            while ((pending >> b) & 1) b++; /* (one is free: see above) */
            in->wbar = (unsigned)b;
            pending |= 1u << b;
            bar_age[b] = j + 1;
            last_bar = b;
            if (!live) tmax = t;
            for (u = 0; u < ru.nd; u++)
                for (k = 0; k < ru.def[u].w; k++) {
                    struct pend *q = &pd[slot_of(&ru.def[u], k)];
                    /* (a counted producer that a guarded load may leave in place stays followed) */
                    if (!(ru.flags & (SASS_RU_COND | SASS_RU_MAYDEF))) q->n = 0;
                    bar_of[slot_of(&ru.def[u], k)] = (signed char)b;
                }
        } else if (!live || t + ss_tab_keys[key].full > tmax) {
            tmax = t + ss_tab_keys[key].full;
        }
        for (u = 0; u < ru.nd && !isb; u++)
            for (k = 0; k < ru.def[u].w; k++) {
                struct pend *q = &pd[slot_of(&ru.def[u], k)];
                if (!(ru.flags & (SASS_RU_COND | SASS_RU_MAYDEF))) q->n = 0;
                if (q->n == NPEND) {
                    /* too many to follow: 15 here lets all before it complete */
                    in->stall = 15;
                    q->n = 0;
                }
                q->key[q->n] = key;
                q->t[q->n] = t;
                q->pk[q->n] = (unsigned char)k;
                q->n++;
            }
        for (u = 0; u < ru.nu; u++)
            for (k = 0; k < ru.use[u].w; k++) {
                struct pend *q = &pd[slot_of(&ru.use[u], k)];
                if (q->rn && q->rt[q->rn - 1] == t && q->rkey[q->rn - 1] == key) continue;
                if (q->rn == NPEND) {
                    q->rmany = 1;
                } else {
                    q->rkey[q->rn] = key;
                    q->rt[q->rn] = t;
                    q->rk[q->rn] = (unsigned char)k;
                    q->rn++;
                }
            }
        live = 1;
        t += in->stall;
    }
    /* the form of the yield bit ptxas uses: set for stall counts 1 to 11 */
    for (j = 0; j < f->n; j++) {
        struct sass_insn *in = &f->v[j].in;
        if (in->cls >= 0) in->noyield = in->stall >= 1 && in->stall <= 11;
    }
    if (nstalled) *nstalled += ns;
    free(pd);
    return 0;
}

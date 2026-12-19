/* sched.c - the scheduling fields of a function, set by rule (docs/sass-sm120.md, section 4c).
 *
 * What is known to be right on the device: an instruction with stall 0 and the yield form ("drain") lets
 * nothing issue behind it until it has completed, so a function of only such instructions needs no
 * analysis; ptxas -O0 writes exactly that.  It costs time: one instruction per round trip of the pipeline.
 *
 * ss_schedule gives plain arithmetic stall counts, so that a value's reader issues no sooner after its
 * producer than ptxas has ever let that pair of instructions follow each other without a barrier wait in
 * between (schedtab.c, collected by ss_collect from ptxas's cubins).  The same for a second writer of a
 * register, and for a writer of a register an earlier instruction reads.  A pair ptxas never showed gets
 * the producer's full latency.  Reuse flags are never set.  Everything else drains.
 *
 * That is the scheduler with SASS_SCHED_NOBAR.  Without it (the scoreboard) the drain is left to BSSY and
 * the rarer control flow, arithmetic of doubles and what the tables do not know: an instruction whose
 * result comes when it comes (a load, MUFU, S2R, a conversion, SHFL, ATOM) holds one of the six barriers
 * until then and its readers wait for it; one that reads its operands late (a store, a load) holds one
 * until it has read them and the next writer of an operand waits; a matrix product is counted with its
 * long gaps; a branch waits for every barrier and gets a stall count.  What was found out on the way is
 * in the comments at each rule and in section 4c.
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
    /* (the names' answer of each class, kept for the tables it was found in: 2% of own SASS's time was these
       strncmps; 0 not yet known, 1 no, 2 yes) */
    static const struct sass_class *tab;
    static unsigned char memo[4096];
    const char *n;
    int i, r;
    if (in->cls < 0) return 1;
    if (ru->flags & (SASS_RU_UNSURE | SASS_RU_CALL | SASS_RU_RET | SASS_RU_EXIT)) return 1;
    if (sp_rel_field(in) >= 0) return 1;
    if (tab != sass_classes) {
        memset(memo, 0, sizeof memo);
        tab = sass_classes;
    }
    if (in->cls < (int)sizeof memo && memo[in->cls]) return memo[in->cls] - 1;
    n = sass_classes[in->cls].name;
    for (i = 0, r = 0; names[i] && !r; i++)
        if (!strncmp(n, names[i], strlen(names[i]))) r = 1;
    if (in->cls < (int)sizeof memo) memo[in->cls] = (unsigned char)(r + 1);
    return r;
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
        if (in->wbar != 7) s->key[kid[j]].nwa++;
        if (in->rbar != 7) s->key[kid[j]].nrb++;
        s->key[kid[j]].hist[in->stall & 15]++;
        if (j + 1 < f->n && f->v[j + 1].in.cls >= 0 && f->v[j + 1].in.stall == 15 && !strncmp(sass_classes[f->v[j + 1].in.cls].name, "NOP", 3))
            s->key[kid[j]].npad++;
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

const char *ss_stat_pre = "ss120";

void ss_stat_write(struct ss_stat *s, FILE *o, int nfiles, long ninsn)
{
    int a;
    long q, npairs = 0;
    int *full = (int *)calloc((size_t)s->nkey + 1, sizeof(int));
    double *tot = (double *)calloc(((size_t)s->nkey + 1) * 4, sizeof(double)); /* by key and register of the result */
    int *nwell = (int *)calloc(((size_t)s->nkey + 1) * 4, sizeof(int));
    int *isp = (int *)calloc((size_t)s->nkey + 1, sizeof(int)), *grp = (int *)calloc((size_t)s->nkey + 1, sizeof(int));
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
               "#include \"sched.h\"\n\nconst struct ss_tkey %s_tab_keys[] = {\n", nfiles, ninsn, ss_stat_pre);
    /* counted: it writes a register, has a barrier at most one time in 20 (ptxas gives arithmetic a
       barrier now and then, a read barrier mostly; the gaps are only taken from the instances without
       one), is no control flow or tensor operation, and its full latency is known */
    for (a = 0; a < s->nkey; a++) {
        const struct ss_key *k = &s->key[a];
        isp[a] = k->n >= 20 && k->nbar * 20 <= k->n && k->ndef == k->n && k->nctl == 0 && !strstr(k->name, "MMA") && full[a] > 0 && full[a] <= 15;
    }
    /* A shape of operands seen too seldom for that is counted like the slowest counted shape of the same
       class and mnemonic, if no shape of them ever has a barrier: an FFMA.FTZ with |R| for an operand is
       taken to be no slower than every other FFMA.FTZ of its class.  (Its pairs are mostly not in the
       table, so it gets the full latency and the allowance on both sides.) */
    for (a = 0; a < s->nkey; a++) {
        const struct ss_key *k = &s->key[a];
        const char *sp = strchr(k->name, ' '), *sp2 = sp ? strchr(sp + 1, ' ') : 0;
        size_t gl = sp2 ? (size_t)(sp2 - k->name) : strlen(k->name);
        int b2, any = 0, ok = 1, gf = 0;
        grp[a] = 0;
        if (isp[a] || k->nbar || k->ndef != k->n || k->nctl || strstr(k->name, "MMA")) continue;
        for (b2 = 0; b2 < s->nkey; b2++) {
            const struct ss_key *o2 = &s->key[b2];
            if (strncmp(o2->name, k->name, gl) || (o2->name[gl] != ' ' && o2->name[gl] != 0)) continue;
            if (o2->nbar || o2->ndef != o2->n || o2->nctl) ok = 0;
            if (isp[b2]) {
                any = 1;
                if (full[b2] > gf) gf = full[b2];
            }
        }
        if (ok && any) grp[a] = gf;
    }
    for (a = 0; a < s->nkey; a++) {
        const struct ss_key *k = &s->key[a];
        int pure = isp[a] || grp[a] > 0;
        const char *mn = strchr(k->name, ' ') + 1;
        /* barred: ptxas gives it a write barrier (and never a read barrier) at least every second time; it
           writes a register and no memory */
        int bar = k->nwb >= 20 && k->nwb * 2 >= k->n && k->nbar == k->nwb && k->ndef == k->n && k->nctl == 0 &&
                  strncmp(mn, "ATOM", 4) && strncmp(mn, "RED", 3) && strncmp(mn, "ST", 2) && strncmp(mn, "TEX", 3) &&
                  strncmp(mn, "TLD", 3) && !strstr(mn, "MMA");
        if (!isp[a] && grp[a] > 0) full[a] = grp[a];
        {
            long cum = 0;
            int sm = 0;
            for (sm = 0; sm < 15; sm++)
                if ((cum += k->hist[sm]) * 50 >= k->n) break;
            bar = (bar ? 8 : 0) | (k->nwa * 2 >= k->n ? 1 : 0) | (k->nrb * 10 >= k->n ? 2 : 0) | (k->n >= 20 ? 4 : 0) |
                  (k->npad * 10 >= k->n && strncmp(strchr(k->name, ' ') + 1, "NOP", 3) ? 16 : 0) | (k->nwa * 50 >= k->n ? 32 : 0);
            fprintf(o, "    {\"%s\", %d, %d, %d, %d},\n", k->name, pure, full[a] > 255 ? 255 : full[a], bar, sm);
        }
    }
    fprintf(o, "};\nconst int %s_tab_nkeys = %d;\nconst struct ss_pair %s_tab_pairs[] = {\n", ss_stat_pre, s->nkey, ss_stat_pre);
    for (q = 0; q < s->npair; q++) {
        const struct ss_cpair *p = &s->pair[q];
        fprintf(o, "{%d,%d,%d,%d},%s", p->p, p->c, p->type, p->min, ++npairs % 8 ? "" : "\n");
    }
    /* A writer behind a reader of its register: the gaps seen are mostly distances (1 or 2 in two thirds of
       the pairs seen a thousand times, up to 43 in the rest), and the one case measured needs 3 (UISETP,
       then UMOV.64 of what it read).  5 is taken for pairs never seen and as the most any pair needs:
       an assumption. */
    fprintf(o, "\n};\nconst long %s_tab_npairs = %ld;\nconst int %s_tab_anti = 5;\n", ss_stat_pre, npairs, ss_stat_pre);
    free(full);
    free(tot);
    free(nwell);
    free(isp);
    free(grp);
}

/* ---- the table ---- */

const struct ss_tkey *ss_tab_keys = ss120_tab_keys;
int ss_tab_nkeys = -1; /* (-1: not chosen yet, tab_init takes sm_120's) */
const struct ss_pair *ss_tab_pairs = ss120_tab_pairs;
long ss_tab_npairs;
int ss_tab_anti;

static int *th; /* names of ss_tab_keys, hashed */
static int thcap;

/* What the instructions of a class and mnemonic are, whatever their operands: 2 ptxas gives one of their
   shapes a write barrier one time in 50 or more (a load, MUFU, S2R; MUFU.TANH has one three times in four
   in one kernel and less than every second time over all: where its reader is far ptxas does without),
   1 it does not and one shape was seen often (arithmetic: its result comes after a fixed time, and ptxas
   never gives it a write barrier), 0 not known. */
static struct grp {
    const char *name;
    size_t len;
    int what;
    int pad; /* ptxas lets NOPs with the longest stall count follow one of their shapes */
} *tg;
static int ntg;

static size_t grp_len(const char *name)
{
    const char *sp = strchr(name, ' '), *sp2 = sp ? strchr(sp + 1, ' ') : 0;
    return sp2 ? (size_t)(sp2 - name) : strlen(name);
}

static int grp_find(const char *name)
{
    size_t l = grp_len(name);
    int i;
    for (i = 0; i < ntg; i++)
        if (tg[i].len == l && !memcmp(tg[i].name, name, l)) return i;
    return -1;
}

/* The same by the mnemonic without its modifiers, whatever the class: for a shape whose own class and
   mnemonic were never seen often (FSETP.EQ.FTZ.AND with two registers, FSETP.LT with a constant).  Only
   "arithmetic" is taken from it, and only if no shape of that mnemonic has a barrier. */
static struct grp *tb;
static int ntb;

static const char *base_of(const char *name, size_t *len)
{
    const char *sp = strchr(name, ' '), *e;
    if (!sp) {
        *len = 0;
        return name;
    }
    for (e = sp + 1; *e && *e != ' ' && *e != '.'; e++)
        ;
    *len = (size_t)(e - sp - 1);
    return sp + 1;
}

static int base_find(const char *name)
{
    size_t l;
    const char *b = base_of(name, &l);
    int i;
    for (i = 0; i < ntb; i++)
        if (tb[i].len == l && !memcmp(tb[i].name, b, l)) return i;
    return -1;
}

static void grp_init(void)
{
    int i, g;
    tb = (struct grp *)malloc(((size_t)ss_tab_nkeys + 1) * sizeof *tb);
    for (i = 0; i < ss_tab_nkeys; i++) {
        int b = ss_tab_keys[i].bar, what = (b & 36) == 36 ? 2 : (b & 4) ? 1 : 0;
        g = base_find(ss_tab_keys[i].name);
        if (g < 0) {
            g = ntb++;
            tb[g].name = base_of(ss_tab_keys[i].name, &tb[g].len);
            tb[g].what = 0;
            tb[g].pad = 0;
        }
        if (ss_tab_keys[i].bar & 32) what = 2; /* (a barrier at all, however seldom the shape) */
        if (what > tb[g].what) tb[g].what = what;
    }
    tg = (struct grp *)malloc(((size_t)ss_tab_nkeys + 1) * sizeof *tg);
    for (i = 0; i < ss_tab_nkeys; i++) {
        int b = ss_tab_keys[i].bar, what = (b & 36) == 36 ? 2 : (b & 4) ? 1 : 0;
        g = grp_find(ss_tab_keys[i].name);
        if (g < 0) {
            g = ntg++;
            tg[g].name = ss_tab_keys[i].name;
            tg[g].len = grp_len(ss_tab_keys[i].name);
            tg[g].what = 0;
            tg[g].pad = 0;
        }
        if (what > tg[g].what) tg[g].what = what;
        if (b & 16) tg[g].pad |= 1;
        if ((b & 6) == 6) tg[g].pad |= 2; /* (often with a read barrier) */
    }
}

/* of each key: the largest gap the table has from it to a reader or second writer, and to a writer of
   what it reads; whether it is a matrix product */
static unsigned char *kmax, *kamax, *kmma;
static int *ktwin; /* a product that adds to RZ: the key of the same product adding to a register, else itself */

static void kmax_init(void)
{
    long q;
    int i;
    kmax = (unsigned char *)calloc((size_t)ss_tab_nkeys + 1, 1);
    kamax = (unsigned char *)calloc((size_t)ss_tab_nkeys + 1, 1);
    kmma = (unsigned char *)calloc((size_t)ss_tab_nkeys + 1, 1);
    for (i = 0; i < ss_tab_nkeys; i++) kmma[i] = strstr(ss_tab_keys[i].name, "MMA") != 0;
    for (q = 0; q < ss_tab_npairs; q++) {
        const struct ss_pair *p = &ss_tab_pairs[q];
        unsigned char *m = (p->type & 3) == SS_T_A ? kamax : kmax;
        if (p->gap > m[p->p]) m[p->p] = p->gap;
    }
    /* A matrix product that adds to RZ takes as long as the one that adds to a register, but ptxas's code
       the table was read from has no reader of one seen (it starts a chain that only the products after it
       read): without its twin's times it was not counted and drained, a read barrier each and the next one
       waiting for it (qcf1c's attention, own SASS: forward 11.5 -> 12.9 ms when its first products of a
       tile added to RZ). */
    ktwin = (int *)malloc(((size_t)ss_tab_nkeys + 1) * sizeof *ktwin);
    for (i = 0; i <= ss_tab_nkeys; i++) ktwin[i] = i;
    for (i = 0; i < ss_tab_nkeys && !getenv("SASS_SCHED_NOMMATWIN"); i++) {
        const char *n = ss_tab_keys[i].name;
        size_t l = strlen(n);
        int k;
        if (!kmma[i] || l < 4 || strcmp(n + l - 4, ", RZ")) continue;
        for (k = 0; k < ss_tab_nkeys; k++)
            if (kmma[k] && strlen(ss_tab_keys[k].name) == l - 1 && !strncmp(ss_tab_keys[k].name, n, l - 1) && ss_tab_keys[k].name[l - 2] == 'R') break;
        if (k == ss_tab_nkeys) continue;
        ktwin[i] = k;
        if (!kmax[i]) kmax[i] = kmax[k];
        if (kamax[i] < kamax[k]) kamax[i] = kamax[k];
    }
}

static void fb_init(void);

static void tab_init(void)
{
    int i;
    if (ss_tab_nkeys < 0)
        ss_tab(120);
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
    grp_init();
    kmax_init();
    fb_init();
}

static int tab_key0(const struct sass_insn *in, int *what)
{
    char kb[400];
    unsigned long h;
    int g;
    key_text(in, kb);
    {
        /* A load whose address has an offset that ptxas's corpus never wrote with it ("LDSM.16.M88.2 R, [R+#]": only
           [R] and [R+UR] are in the table) is the load without it: the offset changes nothing of when its result
           comes, and a load holds a barrier for it anyway. Unknown, it drained: 129 times in each of nwc's
           attention kernels (SASS_SCHED_UNTAB). SASS_SCHED_NOOFFKEY. */
        char *o = strstr(kb, "+#]");
        unsigned long h0 = hash_str(kb) & (unsigned long)(thcap - 1);
        while (th[h0] >= 0 && strcmp(ss_tab_keys[th[h0]].name, kb)) h0 = (h0 + 1) & (unsigned long)(thcap - 1);
        if (th[h0] < 0 && o && !strstr(kb, "MMA") && !getenv("SASS_SCHED_NOOFFKEY"))
            memmove(o, o + 2, strlen(o + 2) + 1);
    }
    g = grp_find(kb);
    *what = g < 0 ? 0 : tg[g].what | tg[g].pad << 4;
    if (!(*what & 15) && !getenv("SASS_SCHED_NOBASE")) {
        g = base_find(kb);
        if (g >= 0 && tb[g].what == 1) *what |= 1;
    }
    /* tcgen05.ld (LDTM): its registers come late, whatever shape - ptxas's corpus has only the .x32 one, and
       the shapes it lacks fell to its group, which ptxas's few LDTMs left without a barrier: nwc's e4m3
       tcgen05 conv read its .x4 results before they came (a misaligned address on the B300) */
    if (strstr(kb, " LDTM")) *what = (*what & ~15) | 2;
    h = hash_str(kb) & (unsigned long)(thcap - 1);
    while (th[h] >= 0) {
        if (!strcmp(ss_tab_keys[th[h]].name, kb)) break;
        h = (h + 1) & (unsigned long)(thcap - 1);
    }
    {
        /* A comparison that ANDs in a predicate ("ISETP.GE.AND P0, PT, R2, 0x0, P0") takes as long as the one
           that does not: ptxas seldom writes the first and the table has no readers of it, so it drained
           (stall 15 and a yield) - three after each other in each staging step of nwc's weight gradient
           kernel. Where the shape with PT there is known as arithmetic, it stands for this one.
           SASS_SCHED_NOPAND. */
        int k0 = th[h];
        size_t l = strlen(kb);
        /* An arithmetic instruction that reads a uniform register in place of a register ("FMUL R, R, UR",
           "VIMNMX.U32 R, R, UR, !PT") is as fast as the one that does not: ptxas's corpus has some of these shapes
           and not others (FMUL.FTZ's, not FMUL's), and those it lacks drained (stall 15 and a yield) - each
           multiply of a loop whose factor px_ra put in a uniform register (PX_URPRO). Unknown, the shape with a
           register there (any class: the operands are what differ) stands for it, if it is arithmetic - and for a
           shape it has seen without a time of its own ("FMUL R, R, UR": pure 0, full 0). SASS_SCHED_NOURKEY. */
        if ((k0 < 0 || (!ss_tab_keys[k0].pure && !ss_tab_keys[k0].full)) && strstr(kb, " UR") && !getenv("SASS_SCHED_NOURKEY")) {
            static char mk[64][96];
            static int mv[64], nm;
            static const struct ss_tkey *mt;
            const char *sp = strchr(kb, ' ');
            char rb[400];
            int m, o = 0, q;
            if (mt != ss_tab_keys) mt = ss_tab_keys, nm = 0;
            for (m = 0; m < nm; m++)
                if (!strcmp(mk[m], kb)) break;
            if (m < nm && mv[m] >= 0) return mv[m];
            if (m < nm) sp = 0; /* (looked for before: none) */
            for (q = 0; sp && sp[q] && o < (int)sizeof rb - 1; q++) {
                /* (an operand that is "UR" whole, after ' ', '[' or '+', ends at ',' ']' '+' or the end) */
                if (sp[q] == 'U' && sp[q + 1] == 'R' && (sp[q - 1] == ' ' || sp[q - 1] == '-' || sp[q - 1] == '|') &&
                    (sp[q + 2] == ',' || sp[q + 2] == 0 || sp[q + 2] == '|'))
                    continue;
                rb[o++] = sp[q];
            }
            rb[o] = 0;
            {
                int kk = -1;
                if (sp && !strchr(kb, '[') && !strstr(kb, "MMA"))
                for (m = 0; m < ss_tab_nkeys; m++) {
                    const char *t = strchr(ss_tab_keys[m].name, ' ');
                    size_t lm = (size_t)(sp - kb), lt = t ? (size_t)(t - ss_tab_keys[m].name) : 0;
                    /* (the same mnemonic: the class's name before its '_') */
                    const char *u1 = memchr(kb, '_', lm), *u2 = t ? memchr(ss_tab_keys[m].name, '_', lt) : 0;
                    if (!t || !u1 || !u2 || u1 - kb != u2 - ss_tab_keys[m].name || memcmp(kb, ss_tab_keys[m].name, (size_t)(u1 - kb)))
                        continue;
                    if (ss_tab_keys[m].pure && !strcmp(t, rb)) {
                        kk = m;
                        break;
                    }
                }
                if (sp && nm < 64 && strlen(kb) < sizeof mk[0]) strcpy(mk[nm], kb), mv[nm++] = kk;
                if (kk >= 0) return kk; /* (else on with what it was: unknown, or known without a time) */
            }
        }
        if ((k0 < 0 || !ss_tab_keys[k0].pure) && l > 3 && !strcmp(kb + l - 3, ", P") && l + 2 < sizeof kb && !getenv("SASS_SCHED_NOPAND")) {
            unsigned long h2;
            strcpy(kb + l, "T");
            h2 = hash_str(kb) & (unsigned long)(thcap - 1);
            while (th[h2] >= 0) {
                if (!strcmp(ss_tab_keys[th[h2]].name, kb)) {
                    if (ss_tab_keys[th[h2]].pure) return th[h2];
                    break;
                }
                h2 = (h2 + 1) & (unsigned long)(thcap - 1);
            }
            kb[l] = 0;
        }
        if (k0 < 0 && kb[0] == 'L' && kb[1] == 'D' && !getenv("SASS_SCHED_NOLDFAM")) {
            /* A load of a shape ptxas's corpus never wrote ("LDSM.16.MT88.2 R, [R]": only .MT88 and .MT88.4) is
               one of its class's loads that holds a barrier: when its result comes is what the barrier says, the
               shape changes nothing of that. Unknown, it drained - 80 times in qcf1c's attention backward kernel,
               each waiting for everything before it (SASS_SCHED_MISSLOG). The class's key with the same mnemonic
               (before the first '.') and the most operands alike stands for it. SASS_SCHED_NOLDFAM. */
            static char fk[64][96];
            static int fv[64], nf;
            static const struct ss_tkey *ft;
            const char *sp = strchr(kb, ' '), *sp2 = sp ? strchr(sp + 1, ' ') : 0, *d = sp ? strchr(sp + 1, '.') : 0;
            size_t lc = sp ? (size_t)(sp - kb) : 0, lmn = d && (!sp2 || d < sp2) ? (size_t)(d - kb) : sp2 ? (size_t)(sp2 - kb) : 0;
            int m, best = -1, bs = -1;
            if (ft != ss_tab_keys) ft = ss_tab_keys, nf = 0;
            for (m = 0; m < nf; m++)
                if (!strcmp(fk[m], kb)) return fv[m];
            for (m = 0; lc && lmn && sp2 && m < ss_tab_nkeys; m++) {
                const char *n = ss_tab_keys[m].name, *t2;
                int sc = 0;
                if (strncmp(n, kb, lmn) || !(n[lmn] == '.' || n[lmn] == ' ') || !(ss_tab_keys[m].bar & 1)) continue;
                t2 = strchr(n + lc + 1, ' ');
                if (t2 && !strcmp(t2, sp2)) sc += 2; /* the same operands */
                if (sc > bs) bs = sc, best = m;
            }
            if (nf < 64 && strlen(kb) < sizeof fk[0]) strcpy(fk[nf], kb), fv[nf++] = best;
            return best;
        }
        return k0;
    }
}

/* a comparison into a predicate (the key's mnemonic): ISETP, FSETP */
/* a load from shared memory whose results come in order with the others' (LDS, LDSM) */
static int shmem_ld(const struct sass_insn *in)
{
    const char *n = sass_classes[in->cls].name;
    return !strncmp(n, "LDS", 3) && strncmp(n, "LDSTS", 5);
}

static int setp_like(const char *name)
{
    const char *sp = strchr(name, ' ');
    return sp && (!strncmp(sp + 1, "ISETP.", 6) || !strncmp(sp + 1, "FSETP.", 6));
}

static int gap_of0(int p, int c, int type, long lo, long hi);

/* the smallest gap ptxas left between producer p and a use of kind type in c; -1: never seen */
static int gap_of(int p, int c, int type)
{
    /* (the last answers in a cache of 4096 by (p, c, type): the table does not change, and the binary search over it was
       1.7% of own SASS's time; ss_tab_pairs is not written in place, only set to another table) */
    static struct { int p, c, type, gap; } gc[4096];
    static const struct ss_pair *gtab;
    static long gn = -1;
    unsigned h;
    long lo = 0, hi = ss_tab_npairs - 1;
    if (p < 0 || c < 0) return -1;
    if (gtab != ss_tab_pairs || gn != (long)ss_tab_npairs) {
        /* (another table - the GPU's arch: the cache begins again) */
        int i_;
        for (i_ = 0; i_ < 4096; i_++)
            gc[i_].p = -1;
        gtab = ss_tab_pairs, gn = (long)ss_tab_npairs;
    }
    h = ((unsigned)p * 2654435761u ^ (unsigned)c * 40503u ^ (unsigned)type * 97u) >> 4 & 4095u;
    if (gc[h].p == p && gc[h].c == c && gc[h].type == type)
        return gc[h].gap;
    gc[h].p = p, gc[h].c = c, gc[h].type = type, gc[h].gap = gap_of0(p, c, type, lo, hi);
    return gc[h].gap;
}

static int gap_of0(int p, int c, int type, long lo, long hi)
{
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

/* A read pair the table does not have.  ptxas's code has the pair of another shape of the same two
   instructions more often than not (ISETP against a constant where the table has it against RZ, an IADD
   with a constant in front of a load whose address the table has computed by one of registers), and
   the time a result takes does not go by the operands beside it.  So, in this order: the smallest gap of
   the same producer to another shape of the reader (its class and mnemonic, the same operand); of
   another shape of the producer to this reader; of other shapes of both; of the two mnemonics with their
   modifiers in whatever class (the forms with a constant or a uniform register).  Matrix products are
   left out (the roles take their operands for four registers).  -1: nothing like it was seen. */
static struct grp *tm; /* by mnemonic and modifiers, whatever the class */
static int ntm;
static int *kg1, *kg2; /* of each key: its group in tg and in tm */
static struct fbe {
    sass_u64 k;
    unsigned char gap, used;
} *fbt;
static unsigned long fbcap;

static const char *mnem_of(const char *name, size_t *len)
{
    const char *sp = strchr(name, ' '), *e;
    if (!sp) {
        *len = 0;
        return name;
    }
    for (e = sp + 1; *e && *e != ' '; e++)
        ;
    *len = (size_t)(e - sp - 1);
    return sp + 1;
}

static int mnem_find(const char *name)
{
    size_t l;
    const char *b = mnem_of(name, &l);
    int i;
    for (i = 0; i < ntm; i++)
        if (tm[i].len == l && !memcmp(tm[i].name, b, l)) return i;
    return -1;
}

static sass_u64 fb_key(int level, int a, int b, int type)
{
    return (sass_u64)level << 56 | (sass_u64)(a & 0xfffff) << 36 | (sass_u64)(b & 0xfffff) << 16 | (sass_u64)(type & 0xffff);
}

static struct fbe *fb_slot(sass_u64 k)
{
    unsigned long h = (unsigned long)((k ^ k >> 29) * 0x9e3779b97f4a7c15ul >> 20) & (fbcap - 1);
    while (fbt[h].used && fbt[h].k != k) h = (h + 1) & (fbcap - 1);
    return &fbt[h];
}

static void fb_put(int level, int a, int b, int type, int gap)
{
    struct fbe *e;
    if (a < 0 || b < 0) return;
    e = fb_slot(fb_key(level, a, b, type));
    if (!e->used || gap < e->gap) e->gap = (unsigned char)gap;
    e->used = 1;
    e->k = fb_key(level, a, b, type);
}

static void fb_init(void)
{
    long q;
    int i;
    tm = (struct grp *)calloc((size_t)ss_tab_nkeys + 1, sizeof *tm);
    kg1 = (int *)malloc(((size_t)ss_tab_nkeys + 1) * sizeof(int));
    kg2 = (int *)malloc(((size_t)ss_tab_nkeys + 1) * sizeof(int));
    for (i = 0; i < ss_tab_nkeys; i++) {
        kg1[i] = grp_find(ss_tab_keys[i].name);
        kg2[i] = mnem_find(ss_tab_keys[i].name);
        if (kg2[i] < 0) {
            kg2[i] = ntm++;
            tm[kg2[i]].name = mnem_of(ss_tab_keys[i].name, &tm[kg2[i]].len);
        }
    }
    fbcap = 1ul << 16;
    while (fbcap < (unsigned long)ss_tab_npairs * 8) fbcap *= 2;
    fbt = (struct fbe *)calloc(fbcap, sizeof *fbt);
    for (q = 0; q < ss_tab_npairs; q++) {
        const struct ss_pair *p = &ss_tab_pairs[q];
        if ((p->type & 3) != SS_T_R || kmma[p->p] || kmma[p->c]) continue;
        fb_put(1, p->p, kg1[p->c], p->type, p->gap);
        fb_put(2, kg1[p->p], p->c, p->type, p->gap);
        fb_put(3, kg1[p->p], kg1[p->c], p->type, p->gap);
        fb_put(4, kg2[p->p], kg2[p->c], p->type, p->gap);
    }
}

static int fb_max = 4;
static long fb_n[6];

/* pg, rg: the groups of the two instructions, tg's index in the low 16 bits and tm's above, 0xffff: none */
static int gap_fb(int p, int pg, int c, int rg, int type)
{
    struct fbe *e;
    int l;
    for (l = 1; l <= fb_max; l++) {
        int a = l == 1 ? p : l == 4 ? (pg >> 16 & 0xffff) : (pg & 0xffff);
        int b = l == 2 ? c : l == 4 ? (rg >> 16 & 0xffff) : (rg & 0xffff);
        if (a < 0 || b < 0 || ((l != 1) && a == 0xffff) || ((l != 2) && b == 0xffff)) continue;
        e = fb_slot(fb_key(l, a, b, type));
        if (e->used) {
            fb_n[l]++;
            return e->gap;
        }
    }
    fb_n[5]++;
    return -1;
}

static int groups_of0(const struct sass_insn *in)
{
    char kb[400];
    int a, b;
    if (in->cls < 0 || strstr(sass_classes[in->cls].name, "MMA")) return (int)0xffffffff;
    key_text(in, kb);
    a = grp_find(kb);
    b = mnem_find(kb);
    return (int)((unsigned)(a < 0 ? 0xffff : a) | (unsigned)(b < 0 ? 0xffff : b) << 16);
}

/* tab_key and groups_of of the instructions seen lately, by what they are (sass_insn_key) under the tables in use:
   both start from sass_print's text, and the scheduler and px_isel's cleanup (ss_gap_insn) ask for those of the same
   instructions again and again. A slot holds the last instruction hashed to it. */
#ifndef KC_N
#define KC_N 16384
#endif
static struct kc {
    sass_u64 k[SASS_KEYW + 1];
    int nk, have; /* have: 1 key and what, 2 groups */
    int key, what, grp;
} *kc;

/* Which fields of a class the key text (key_text) does not tell apart: a register, predicate or B register other than
   RZ / URZ / PT / UPT, a hexadecimal or decimal constant - printed only plainly ("{n}", in no condition), after the
   mnemonic, with a character before and after it that key_text takes as the end of a name or number. Their values
   go into the cache's key as one (0), so that the instructions of one shape share a slot whatever their registers.
   Bit 31: worked out. */
static struct {
    const struct sass_class *tab;
    unsigned *mask;
    int n;
} sk[4]; /* (one for each table: px selects in sm_120's and turns that into the target's) */

static int sk_before(int c) { return c == ' ' || c == ',' || c == '[' || c == '(' || c == '|' || c == '-' || c == '+' || c == '!' || c == '~'; }

static unsigned sk_class(int cls)
{
    const struct sass_class *c = &sass_classes[cls];
    const char *f = c->fmt, *s;
    unsigned ok = 0, bad = 0;
    int depth = 0, space = 0;
    if (c->flags & SASS_CF_OWNGUARD) return 1u << 31;
    for (s = f; *s;) {
        int idx = -1, kind;
        const char *b = s, *e;
        if (*s == '}') {
            depth--;
            s++;
            continue;
        }
        if (*s != '{') {
            if (*s == ' ' && !depth) space = 1;
            s++;
            continue;
        }
        s++;
        if (*s == 'r') {
            s += 2;
        } else {
            idx = 0;
            while (*s >= '0' && *s <= '9') idx = idx * 10 + (*s++ - '0');
        }
        if (*s != '}') {
            /* (a condition or another way of printing: the field's value counts) */
            if (idx >= 0 && idx < 31) bad |= 1u << idx;
            while (*s && *s != '?' && *s != '}') s++;
            if (*s == '?') {
                depth++;
                s++;
            } else if (*s == '}')
                s++;
            continue;
        }
        s++;
        if (idx < 0 || idx >= 31 || idx >= c->nf) continue;
        kind = c->f[idx].kind;
        if (kind != SASS_K_REG && kind != SASS_K_UREG && kind != SASS_K_PRED && kind != SASS_K_UPRED && kind != SASS_K_BREG && kind != SASS_K_HEX &&
            kind != SASS_K_SCALED && kind != SASS_K_DEC) {
            bad |= 1u << idx;
            continue;
        }
        /* (after the mnemonic; the characters around it its own, not another field's or a condition's) */
        e = s;
        while (!strncmp(e, "{r", 2) && e[2] >= '0' && e[2] <= '9' && !strncmp(e + 3, "?.reuse}", 8)) e += 11;
        if (!space || b == f || !sk_before((unsigned char)b[-1]) ||
            !(*e == 0 || *e == ',' || *e == ']' || *e == ' ' || *e == ')' || *e == '|' || *e == ';' || *e == '+' || (*e == '.' && kind != SASS_K_DEC)) ||
            (*e == 0 && depth))
            bad |= 1u << idx;
        else
            ok |= 1u << idx;
    }
    return (ok & ~bad) | 1u << 31;
}

static int shape_key(const struct sass_insn *in, sass_u64 *k)
{
    const struct sass_class *c = &sass_classes[in->cls];
    unsigned m, *mk;
    int j, t, n = 0;
    for (t = 0; t < 4 && sk[t].tab && (sk[t].tab != sass_classes || sk[t].n != sass_nclasses); t++)
        ;
    if (t == 4) {
        free(sk[3].mask);
        memset(&sk[3], 0, sizeof sk[3]);
        t = 3;
    }
    if (!sk[t].tab) {
        if (!(sk[t].mask = (unsigned *)calloc((size_t)sass_nclasses + 1, sizeof *sk[t].mask))) return sass_insn_key(in, k);
        sk[t].tab = sass_classes;
        sk[t].n = sass_nclasses;
    }
    mk = sk[t].mask;
    if (in->cls >= sk[t].n) return sass_insn_key(in, k);
    if (!mk[in->cls]) mk[in->cls] = sk_class(in->cls);
    m = mk[in->cls];
    k[n++] = (sass_u64)(size_t)sass_classes;
    k[n++] = (sass_u64)(unsigned)in->cls | (sass_u64)1 << 40;
    k[n++] = (sass_u64)in->noyield | (sass_u64)in->ex << 32;
    for (j = 0; j < c->nf; j++) {
        sass_u64 v = in->f[j];
        if (m >> j & 1) {
            unsigned w = c->f[j].width;
            switch (c->f[j].kind) {
            case SASS_K_REG: v = v == 255 ? 255 : 0; break;
            case SASS_K_UREG: v = v == ((sass_u64)1 << w) - 1 ? v : 0; break;
            case SASS_K_PRED:
            case SASS_K_UPRED: v = v == 7 ? 7 : 0; break;
            default: v = 0;
            }
        }
        k[n++] = v;
    }
    return n;
}

static struct kc *kc_of(const struct sass_insn *in)
{
    sass_u64 k[SASS_KEYW + 1];
    int nk;
    struct kc *e;
    if (!kc && !(kc = (struct kc *)calloc(KC_N, sizeof *kc))) return 0;
    nk = shape_key(in, k);
    k[nk++] = (sass_u64)(size_t)ss_tab_keys;
    e = &kc[sass_key_hash(k, nk) & (KC_N - 1)];
    if (e->nk != nk || memcmp(e->k, k, (size_t)nk * sizeof *k)) {
        memcpy(e->k, k, (size_t)nk * sizeof *k);
        e->nk = nk;
        e->have = 0;
    }
    return e;
}

static int tab_key(const struct sass_insn *in, int *what)
{
    struct kc *e = in->cls >= 0 ? kc_of(in) : 0;
    if (!e) return tab_key0(in, what);
    if (!(e->have & 1)) {
        e->key = tab_key0(in, &e->what);
        e->have |= 1;
    }
    *what = e->what;
    return e->key;
}

/* ss_pick (px_cc's weighing of the orders and allocations it tries): the rules below marked "not under ss_pick"
   are left out, so that what the scheduler says a candidate costs - and with it which candidate is taken - stays
   as before they came; the code taken gets them. They changed the picks (an ink3d conv kernel took 122 registers
   and spilled, then 100 without: 1.77 -> 2.95 ms) where they were meant to change only the fields. */
int ss_pick;
static int ss_new(const char *off) { return !ss_pick && !getenv(off); }

/* tab_key, and an arithmetic shape ptxas's corpus lacks only by an operand's absolute value or sign ("FFMA.FTZ R,
   R, R, |R|"): the modifiers cost no time, the shape without them stands for it if it is arithmetic. Unknown, its
   readers took any_gap's 15 - an online softmax's rescale of qcf1c's attention backward behind each such FFMA,
   where ptxas has 4. Not under ss_pick; SASS_SCHED_NOABSKEY. */
static int sched_key(const struct sass_insn *in, int *what)
{
    int k0 = tab_key(in, what);
    char kb[400], rb[400];
    const char *sp;
    int o = 0, q;
    unsigned long h2;
    if (k0 >= 0 || in->cls < 0 || !ss_new("SASS_SCHED_NOABSKEY")) return k0;
    key_text(in, kb);
    if (!(strchr(kb, '|') || strstr(kb, " -R") || strstr(kb, " -#")) || strchr(kb, '[') || strstr(kb, "MMA")) return k0;
    sp = strchr(kb, ' ');
    for (q = 0; kb[q] && o < (int)sizeof rb - 1; q++) {
        if (sp && kb + q > sp && kb[q] == '|') continue;
        if (sp && kb + q > sp && kb[q] == '-' && kb[q - 1] == ' ' && (kb[q + 1] == 'R' || kb[q + 1] == '#')) continue;
        rb[o++] = kb[q];
    }
    rb[o] = 0;
    h2 = hash_str(rb) & (unsigned long)(thcap - 1);
    while (th[h2] >= 0) {
        if (!strcmp(ss_tab_keys[th[h2]].name, rb)) return ss_tab_keys[th[h2]].pure ? th[h2] : k0;
        h2 = (h2 + 1) & (unsigned long)(thcap - 1);
    }
    return k0;
}

static int groups_of(const struct sass_insn *in)
{
    struct kc *e = in->cls >= 0 ? kc_of(in) : 0;
    if (!e) return groups_of0(in);
    if (!(e->have & 2)) {
        e->grp = groups_of0(in);
        e->have |= 2;
    }
    return e->grp;
}

/* ---- the scheduler ---- */

#define GAP_ANY 15 /* what a result of a counted instruction is taken to need at most, for any reader */

struct pend {
    int key[NPEND], ix[NPEND]; /* producers that may still be on their way: key, instruction */
    long t[NPEND];
    unsigned char pk[NPEND];
    int n;
    int rkey[NPEND], rix[NPEND]; /* readers */
    long rt[NPEND];
    unsigned char rk[NPEND];
    int rn;
    long told, rold; /* when the last of those no longer listed is done with, -1: none */
    int oix, roix;
};

struct sched {
    struct sp_func *f;
    unsigned char *fixed; /* instructions that take no more stall (they drain) */
    struct pend *pd;
    /* the slots that have had a producer or reader listed since clear_pend (only they can need moving in add_stall,
       which went over all 1024 for every stall added: 3% of own SASS's time) */
    short act[NSLOT];
    int nact;
    unsigned char isact[NSLOT];
    int *cs, ncs; /* the counted instructions since control flow */
    long t;       /* when the instruction being looked at issues */
    int j;
    int *grp;     /* groups_of each instruction */
};

/* The instruction at j must issue need later than it would, because of something at instruction pix:
   stall goes onto the last counted instruction at or after pix that has room (more stall anywhere
   between the two is right), and the times of everything behind that are moved. */
static long add_stall(struct sched *c, long need, int pix)
{
    int q, k, a;
    for (q = c->ncs - 1; q >= 0 && need > 0 && c->cs[q] >= pix; q--) {
        struct sass_insn *b = &c->f->v[c->cs[q]].in;
        long room = 15 - (long)b->stall, take = need < room ? need : room;
        if (take <= 0 || c->fixed[c->cs[q]]) continue;
        b->stall += (unsigned)take;
        need -= take;
        c->t += take;
        for (a = 0; a < c->nact; a++) {
            struct pend *p = &c->pd[c->act[a]];
            for (k = 0; k < p->n; k++)
                if (p->ix[k] > c->cs[q]) p->t[k] += take;
            for (k = 0; k < p->rn; k++)
                if (p->rix[k] > c->cs[q]) p->rt[k] += take;
            if (p->told >= 0 && p->oix > c->cs[q]) p->told += take;
            if (p->rold >= 0 && p->roix > c->cs[q]) p->rold += take;
        }
    }
    return need;
}

/* A matrix product can need more cycles than the instructions between it and its reader can hold as
   stall counts (ptxas puts instructions that do nothing there): then the product drains, which lets
   nothing issue until it is done. */
static void want(struct sched *c, long te, int gap, int pix)
{
    if (te + gap > c->t && add_stall(c, te + gap - c->t, pix) > 0 && pix >= 0 && pix < c->f->n && c->f->v[pix].in.cls >= 0 &&
        strstr(sass_classes[c->f->v[pix].in.cls].name, "MMA")) {
        c->f->v[pix].in.stall = 0;
        c->fixed[pix] = 1;
    }
}

static int cap(int g) { return g > GAP_ANY ? GAP_ANY : g; }

/* The gap taken for a pair the table does not have, and in front of control flow: the producer's full
   latency (the largest gap to its well-sampled readers) and 2.  The 2 is an allowance for readers that
   want more than the common ones (FMUL's result is read by FFMA at 4 and by LOP3 at 5): an assumption,
   held up only by the tests passing. */
static int any_gap(int key)
{
    int g = key >= 0 && ss_tab_keys[key].pure ? ss_tab_keys[key].full + 2 : GAP_ANY;
    /* (a matrix product: the largest gap seen, often a distance, never too little - but no more than 30: of the
       table's 300 pairs of a product and an arithmetic reader of its result ptxas never left less than 26 (IMMA)
       or 28 (every HMMA / QMMA / OMMA kind with an F32 result); the largest, 42 to 76, had nwc's attention
       backward stall 15 three and four times running after each fp8 product whose result a FADD.FTZ read.
       SASS_SCHED_MMALAT=n: n; 0: the largest, as before) */
    static int ml = -1;
    if (ml < 0) ml = getenv("SASS_SCHED_MMALAT") ? atoi(getenv("SASS_SCHED_MMALAT")) : 30;
    if (key >= 0 && kmma[key]) return ml > 0 && kmax[key] + 2 > ml ? ml : kmax[key] + 2;
    return g > GAP_ANY ? GAP_ANY : g;
}

/* the same for a writer of what the instruction reads */
static int anti_gap(int key)
{
    /* (a matrix product has read its operands 8 cycles after it issues: the gap of 442 of the 520 kinds of pair
       of a product and an arithmetic writer of an operand seen 30 times or more in ptxas's code, the others
       are distances. 10 here. It was the largest gap of the table and two, 98 for OMMA: with more than three
       products reading one fragment the oldest is only known by this, and the load of the next fragment
       waited for it, which a product can only do by draining - 204 of the 2,200 products of ultra's conv
       kernels did. SASS_SCHED_MMAANTIANY=n: n; 0: the largest) */
    static int ma = -1;
    if (ma < 0) ma = getenv("SASS_SCHED_MMAANTIANY") ? atoi(getenv("SASS_SCHED_MMAANTIANY")) : 10;
    if (key >= 0 && kmma[key] && ma > 0) return ma;
    if (key >= 0 && kmma[key]) return (kamax[key] > kmax[key] ? kamax[key] : kmax[key]) + 2;
    return ss_tab_anti;
}

static void clear_pend(struct sched *c)
{
    struct pend *pd = c->pd;
    int i;
    memset(pd, 0, NSLOT * sizeof *pd);
    for (i = 0; i < NSLOT; i++) pd[i].told = pd[i].rold = -1;
    memset(c->isact, 0, sizeof c->isact);
    c->nact = 0;
}

static void pend_active(struct sched *c, const struct pend *q)
{
    const int s = (int)(q - c->pd);
    if (!c->isact[s]) c->isact[s] = 1, c->act[c->nact++] = (short)s;
}

/* An instruction without a class is carried as its two words; the scheduling fields are at the same bits
   in every instruction (105 to 124), so they can be set there: it drains, with the given wait mask. */
static void raw_sched(struct sass_insn *in, unsigned wait)
{
    in->raw_hi &= ~((((sass_u64)1 << 20) - 1) << 41);
    in->raw_hi |= (sass_u64)7 << 46 | (sass_u64)7 << 49 | (sass_u64)(wait & 63) << 52;
}

/* Whether something after instruction j writes a register that j reads before control flow comes, or
   control flow comes: then j, which may read its operands late (a store, a load, a product of doubles:
   ptxas gives all of these read barriers), holds a read barrier.  However far the writer is: ptxas has a
   SEL wait for the read barrier of a load from shared memory 25 instructions and 79 cycles before it. */
static int listed(const char *list, const char *mn);
static const int *lw_ixof; /* (ss_schedule's: where the instruction with an id stands) */
static int lw_writes(const struct sass_ru *ru, const struct sass_ru *me)
{
    int u, k, v, m;
    for (u = 0; u < ru->nd; u++)
        for (k = 0; k < ru->def[u].w; k++)
            for (v = 0; v < me->nu; v++)
                for (m = 0; m < me->use[v].w; m++)
                    if (slot_of(&ru->def[u], k) == slot_of(&me->use[v], m)) return 1;
    return 0;
}

/* the first instruction after j on its straight line that reads what j writes, or control flow (which waits for every
   barrier held): where j's result barrier is waited for at the latest */
static int first_reader(const struct sp_func *f, int j, const struct sass_ru *rus)
{
    int i;
    for (i = j + 1; i < f->n && i < j + 512; i++) {
        const struct sass_insn *in = &f->v[i].in;
        const char *nm;
        if (in->cls < 0 || lw_writes(&rus[j], &rus[i]))
            return i;
        nm = sass_classes[in->cls].name;
        if (!strncmp(nm, "BRA", 3) || !strncmp(nm, "BSYNC", 5) || !strncmp(nm, "EXIT", 4) || !strncmp(nm, "RET", 3) || !strncmp(nm, "CALL", 4) ||
            !strncmp(nm, "BAR", 3) || !strncmp(nm, "BRX", 3) || !strncmp(nm, "JM", 2) || !strncmp(nm, "WARPSYNC", 8) || !strncmp(nm, "BREAK", 5))
            return i;
    }
    return i;
}

/* (SASS_SCHED_RCF=n: control flow is followed, both ways of a branch, and only a writer no more than n
   instructions behind j on some way counts - an instruction takes a cycle at the least, and ptxas gives a load
   in a loop no read barrier for the next round's write of its address. Unset: as described above.) */
static int late_writer_cf(const struct sp_func *f, int j, const struct sass_ru *rus, int lim)
{
    const struct sass_ru *me = &rus[j];
    int st[128][2], ns = 0, seen[256][2], nseen = 0, x;
    st[ns][0] = j + 1, st[ns++][1] = lim;
    while (ns) {
        int i = st[--ns][0], rem = st[ns][1];
        for (; rem > 0; i++, rem--) {
            const struct sass_insn *in;
            const char *nm;
            if (i >= f->n) break; /* (the function's end) */
            for (x = 0; x < nseen && !(seen[x][0] == i && seen[x][1] >= rem); x++)
                ;
            if (x < nseen) break;
            if (nseen < 256) seen[nseen][0] = i, seen[nseen++][1] = rem;
            in = &f->v[i].in;
            if (in->cls < 0) return 1;
            if (lw_writes(&rus[i], me)) return 1;
            nm = sass_classes[in->cls].name;
            if (!strncmp(nm, "EXIT", 4) || !strncmp(nm, "RET", 3)) {
                continue;
            }
            if (!strncmp(nm, "BRA", 3)) {
                int t = f->v[i].tgt >= 0 && f->v[i].tgt < f->nextid && lw_ixof ? lw_ixof[f->v[i].tgt] : -1;
                if (t < 0 || ns >= 127) return 1;
                st[ns][0] = t, st[ns++][1] = rem - 1;
                continue;
            }
            if (!strncmp(nm, "BRX", 3) || !strncmp(nm, "JMX", 3) || !strncmp(nm, "JMP", 3) || !strncmp(nm, "CALL", 4) || !strncmp(nm, "BREAK", 5)) return 1;
            if (rus[i].flags & (SASS_RU_UNSURE | SASS_RU_CALL | SASS_RU_RET)) return 1;
        }
    }
    return 0;
}

/* (A load or MUFU holds a read barrier only if, on some way from it, an instruction writes
   one of its operands before one has waited for its result - what reads or writes the result register waits
   for the write barrier, and so does control flow that closes everything (BSYNC, a branch backwards): the
   load is done then and reads nothing any more. 64 instructions are looked at on each way (SASS_SCHED_RCF2=n:
   n); a way that is longer counts as a writer. SASS_SCHED_NORCF2: as late_writer says below. An instruction count alone does not do: with only writers within 16
   instructions counted ufsm's kernels fault, a load reads its operands until it is done.) */
static int late_writer_res(const struct sp_func *f, int j, const struct sass_ru *rus, const unsigned char *ctls, int lim)
{
    const struct sass_ru *me = &rus[j];
    int st[128][2], ns = 0, seen[512][2], nseen = 0, x, u, k, v, m;
    if (!me->nd) return 1;
    st[ns][0] = j + 1, st[ns++][1] = lim;
    while (ns) {
        int i = st[--ns][0], rem = st[ns][1];
        for (;; i++, rem--) {
            const struct sass_insn *in;
            const struct sass_ru *ru;
            const char *nm;
            int waits = 0;
            if (i >= f->n) break;
            if (rem <= 0) return 1;
            for (x = 0; x < nseen && !(seen[x][0] == i && seen[x][1] >= rem); x++)
                ;
            if (x < nseen) break;
            if (nseen == 512) return 1;
            seen[nseen][0] = i, seen[nseen++][1] = rem;
            in = &f->v[i].in;
            if (in->cls < 0) return 1;
            ru = &rus[i];
            nm = sass_classes[in->cls].name;
            if (ru->flags & (SASS_RU_UNSURE | SASS_RU_CALL | SASS_RU_RET)) return 1;
            for (u = 0; u < ru->nu && !waits; u++)
                for (k = 0; k < ru->use[u].w && !waits; k++)
                    for (v = 0; v < me->nd; v++)
                        for (m = 0; m < me->def[v].w; m++)
                            if (slot_of(&ru->use[u], k) == slot_of(&me->def[v], m)) waits = 1;
            for (u = 0; u < ru->nd && !waits; u++)
                for (k = 0; k < ru->def[u].w && !waits; k++)
                    for (v = 0; v < me->nd; v++)
                        for (m = 0; m < me->def[v].w; m++)
                            if (slot_of(&ru->def[u], k) == slot_of(&me->def[v], m)) waits = 1;
            if (waits) break;
            if (lw_writes(ru, me)) return 1;
            if (!strncmp(nm, "EXIT", 4)) {
                continue;
            }
            if (!strncmp(nm, "BRA", 3)) {
                int t = f->v[i].tgt >= 0 && f->v[i].tgt < f->nextid && lw_ixof ? lw_ixof[f->v[i].tgt] : -1;
                if (t < 0 || ns >= 127) return 1;
                if (t <= i) { /* (backwards: it waits for all that is held) */
                        continue;
                }
                st[ns][0] = t, st[ns++][1] = rem - 1;
                continue;
            }
            if (!strncmp(nm, "BSYNC", 5) && getenv("SASS_SCHED_BSYNCCLOSE")) break;
            if (!strncmp(nm, "BSSY", 4) || !strncmp(nm, "NOP", 3)) continue;
            if (ctls[i]) return 1;
        }
    }
    return 0;
}

/* The index of the first instruction after j, in a straight line, that reads or writes a register j writes
   (f->n where control flow or the function's end comes first): when a load's result is first wanted. */
static int first_use(const struct sp_func *f, int j, const struct sass_ru *rus, const unsigned char *ctls)
{
    const struct sass_ru *me = &rus[j];
    int i, u, k, d, m;
    for (i = j + 1; i < f->n && i < j + 512; i++) {
        const struct sass_ru *r = &rus[i];
        if (f->v[i].in.cls < 0 || ctls[i]) return f->n;
        for (d = 0; d < me->nd; d++)
            for (m = 0; m < me->def[d].w; m++) {
                for (u = 0; u < r->nu; u++)
                    for (k = 0; k < r->use[u].w; k++)
                        if (slot_of(&r->use[u], k) == slot_of(&me->def[d], m)) return i;
                for (u = 0; u < r->nd; u++)
                    for (k = 0; k < r->def[u].w; k++)
                        if (slot_of(&r->def[u], k) == slot_of(&me->def[d], m)) return i;
            }
    }
    return f->n;
}

static int late_writer(const struct sp_func *f, int j, const struct sass_ru *rus, const unsigned char *ctls)
{
    const struct sass_ru *me = &rus[j];
    int i, u, k, v, m;
    if (!me->nu) return 0;
    if (!getenv("SASS_SCHED_NORCF2") && f->v[j].in.cls >= 0 &&
        (!strncmp(sass_classes[f->v[j].in.cls].name, "LD", 2) || !strncmp(sass_classes[f->v[j].in.cls].name, "MUFU", 4)) &&
        (!getenv("SASS_SCHED_RCFK") || listed(getenv("SASS_SCHED_RCFK"), sass_classes[f->v[j].in.cls].name)) &&
        (!getenv("SASS_SCHED_RCFR") || (j >= atoi(getenv("SASS_SCHED_RCFR")) && j < atoi(strchr(getenv("SASS_SCHED_RCFR"), ':') + 1) && (!getenv("SASS_SCHED_RCFN") || f->n == atoi(getenv("SASS_SCHED_RCFN"))))))
        return late_writer_res(f, j, rus, ctls, getenv("SASS_SCHED_RCF2") && atoi(getenv("SASS_SCHED_RCF2")) > 0 ? atoi(getenv("SASS_SCHED_RCF2")) : 64);
    if (getenv("SASS_SCHED_RCF") && atoi(getenv("SASS_SCHED_RCF")) > 0 && (!getenv("SASS_SCHED_RCFK") || listed(getenv("SASS_SCHED_RCFK"), sass_classes[f->v[j].in.cls].name)))
        return late_writer_cf(f, j, rus, atoi(getenv("SASS_SCHED_RCF")));
    for (i = j + 1; i < f->n; i++) {
        const struct sass_ru *ru = &rus[i];
        if (f->v[i].in.cls < 0) return 1;
        if (ctls[i] && strncmp(sass_classes[f->v[i].in.cls].name, "NOP", 3)) return 1;
        for (u = 0; u < ru->nd; u++)
            for (k = 0; k < ru->def[u].w; k++)
                for (v = 0; v < me->nu; v++)
                    for (m = 0; m < me->use[v].w; m++)
                        if (slot_of(&ru->def[u], k) == slot_of(&me->use[v], m)) return 1;
    }
    return i < f->n ? 0 : 1;
}

/* Arithmetic of doubles and conversions to and from 64 bits, by name (the table's mark for them, the NOPs
   ptxas lets follow, misses the shapes it saw seldom and has shapes that are none). */
static int is_double(const struct sass_insn *in)
{
    static const char *const d[] = {"DADD", "DMUL", "DFMA", "DSETP", "DMNMX", 0};
    const char *n = sass_classes[in->cls].name;
    char t[300];
    int i;
    for (i = 0; d[i]; i++)
        if (!strncmp(n, d[i], strlen(d[i]))) return 1;
    if (strncmp(n, "F2F", 3) && strncmp(n, "F2I", 3) && strncmp(n, "I2F", 3) && strncmp(n, "FRND", 4) && strncmp(n, "MUFU", 4)) return 0;
    sass_print(in, 0, t);
    for (i = 0; t[i] && t[i] != ' '; i++)
        ;
    if (t[0] == '@')
        for (i++; t[i] && t[i] != ' '; i++)
            ;
    t[i] = 0;
    return strstr(t, ".F64") || strstr(t, ".S64") || strstr(t, ".U64") || strstr(t, "64H") != 0;
}

/* Instructions that read or write a register the roles do not follow (the return address, the B
   registers of BSSY, the base of local memory): they drain, so that nothing is said about when. */
static int hidden_reg(const struct sass_insn *in)
{
    static const char *const d[] = {"RPCMOV", "BMOV", "B2R", "R2B", "GETLMEMBASE", "SETLMEMBASE", "SETCTAID", "PMTRIG", 0};
    const char *n = sass_classes[in->cls].name;
    int i;
    for (i = 0; d[i]; i++)
        if (!strncmp(n, d[i], strlen(d[i]))) return 1;
    return 0;
}

/* SASS_SCHED_ONLY=A,B (barriers) and SASS_SCHED_SLOW=A,B (arithmetic not counted without barriers): only the
   mnemonics that begin so, to find the one that breaks something; with a ! in front, all but those */
static int listed(const char *list, const char *mn)
{
    const char *e = list + (list[0] == '!');
    int hit = 0;
    while (*e) {
        size_t l = strcspn(e, ",");
        if (l && !strncmp(mn, e, l)) hit = 1;
        e += l + (e[l] == ',');
    }
    return hit != (list[0] == '!');
}

/* A matrix product that adds to what the one before it made (its accumulator, the operand at bit 64): the table has
   40 cycles for HMMA.16816.F32 to HMMA.16816.F32, the least ptxas left where nothing in between waited; but ptxas
   puts 29 between them in the pairs of nwc's conv kernels where the second waits for the LDSM of its fragment (54
   of 300, the least it left), and no wait gives time the product has not taken. SASS_SCHED_MMADEP=n: n, 0 the
   table's. */
static int mma_dep(int pk, int rk, int pos)
{
    static int md = -1;
    /* (whether a key is an HMMA.16816.F32 one, kept for the table it was found in: 1 no, 2 yes) */
    static const struct ss_tkey *mtab;
    static unsigned char *mhm;
    static int mn;
    if (md < 0) md = getenv("SASS_SCHED_MMADEP") ? atoi(getenv("SASS_SCHED_MMADEP")) : 29;
    if (!md || pk < 0 || rk < 0 || !ktwin || ktwin[pk] != ktwin[rk] || pos != 64) return -1;
    if (mtab != ss_tab_keys || mn != ss_tab_nkeys) {
        free(mhm);
        mhm = (unsigned char *)calloc((size_t)ss_tab_nkeys + 1, 1);
        mtab = ss_tab_keys;
        mn = ss_tab_nkeys;
    }
    if (pk < mn && mhm) {
        if (!mhm[pk]) mhm[pk] = strstr(ss_tab_keys[pk].name, "HMMA.16816.F32") ? 2 : 1;
        if (mhm[pk] == 1) return -1;
    } else if (!strstr(ss_tab_keys[pk].name, "HMMA.16816.F32"))
        return -1;
    return md;
}

/* SASS_SCHED_MISSLOG=1 (stderr) or =FILE (appended, one process after another): the audit of what the table
   lacks, summed. Each instruction with a register result that is not counted (it holds a barrier or drains, as
   SASS_SCHED_UNTAB names them one by one), by its key (or class, with no key), weighted 16 for each loop it is
   in (the back branches around it). "ptx" marks a key ptxas gives a write barrier (a load: no miss); the rest
   are the misses, the forms the table has no times for (HMMA.16816.F32.BF16 R, R, R, RZ was one: each drained
   and serialised the products). After each function scheduled (each of px_compile's tries
   is one: the lines say what every try met): "schedmiss KIND PTX WEIGHT COUNT NAME" per key, most weight first, and
   "schedmiss-total WEIGHT COUNT" of the misses; sum them over functions and processes. */
struct missent { char name[120]; char kind; char ptx; long n; double w; };
static struct missent *miss_t;
static int miss_n, miss_cap;
static const char *miss_env;

static int miss_cmp(const void *a, const void *b)
{
    double d = ((const struct missent *)b)->w - ((const struct missent *)a)->w;
    return d > 0 ? 1 : d < 0 ? -1 : 0;
}

static void miss_dump(void)
{
    FILE *o = !strcmp(miss_env, "1") ? stderr : fopen(miss_env, "a");
    double tw = 0;
    long tn = 0;
    int i;
    if (!o) return;
    qsort(miss_t, (size_t)miss_n, sizeof *miss_t, miss_cmp);
    for (i = 0; i < miss_n; i++) {
        fprintf(o, "schedmiss %s %s %.0f %ld %s\n", miss_t[i].kind ? "bar" : "drain", miss_t[i].ptx ? "ptx" : "-", miss_t[i].w, miss_t[i].n, miss_t[i].name);
        if (!miss_t[i].ptx) tw += miss_t[i].w, tn += miss_t[i].n;
    }
    fprintf(o, "schedmiss-total %.0f %ld\n", tw, tn);
    if (o != stderr) fclose(o);
    miss_n = 0;
}

static void miss_add(const char *name, int bar, int ptx, double w)
{
    int i;
    for (i = 0; i < miss_n; i++)
        if (miss_t[i].kind == bar && !strcmp(miss_t[i].name, name)) break;
    if (i == miss_n) {
        if (miss_n == miss_cap) {
            miss_cap = miss_cap ? miss_cap * 2 : 256;
            miss_t = (struct missent *)realloc(miss_t, (size_t)miss_cap * sizeof *miss_t);
        }
        memset(&miss_t[i], 0, sizeof miss_t[i]);
        strncpy(miss_t[i].name, name, sizeof miss_t[i].name - 1); /* (C89: no snprintf; memset put the 0 at the end) */
        miss_t[i].kind = (char)bar;
        miss_t[i].ptx = (char)ptx;
        miss_n++;
    }
    miss_t[i].n++;
    miss_t[i].w += w;
}

int ss_sched_bar = -1;

void ss_gap_prep(const struct sass_insn *in, struct ss_gi *g)
{
    memset(g, 0, sizeof *g);
    tab_init();
    if (in->cls < 0) return;
    g->ok = 1;
    sass_roles(in, &g->ru);
    g->key = tab_key(in, &g->what);
    g->ctl = is_control(in, &g->ru);
    g->grp = groups_of(in);
    g->mma = strstr(sass_classes[in->cls].name, "MMA") != 0;
    /* (as ss_schedule takes them) */
    if (g->ctl || is_double(in) || hidden_reg(in)) g->how = SS_K_DRAIN;
    else if (g->mma) g->how = g->key >= 0 && kmax[g->key] ? SS_K_COUNTED : SS_K_DRAIN;
    else if (g->key >= 0 && ss_tab_keys[g->key].pure) g->how = SS_K_COUNTED;
    else if ((g->what & 15) == 2 || ((g->what & 15) == 1 && (g->what & 32))) g->how = SS_K_BARRIER;
    else if ((g->what & 15) == 1) g->how = SS_K_COUNTED;
    else g->how = SS_K_DRAIN;
}

int ss_gap_pair(const struct ss_gi *p, const struct ss_gi *r, int *kind)
{
    const struct sass_ru *pu = &p->ru, *ru = &r->ru;
    int pk = p->key, rk = r->key, u, k, d, m, g, best = 0, seen = 0, mma = p->mma, how = p->how, rpure;
    if (kind) *kind = SS_K_DRAIN;
    if (!p->ok || !r->ok) return 0;
    rpure = rk >= 0 && ss_tab_keys[rk].pure && !r->ctl;
    if (kind) *kind = how;
    for (d = 0; d < pu->nd; d++)
        for (m = 0; m < pu->def[d].w; m++)
            for (u = 0; u < ru->nu; u++)
                for (k = 0; k < ru->use[u].w; k++) {
                    if (slot_of(&pu->def[d], m) != slot_of(&ru->use[u], k)) continue;
                    seen = 1;
                    g = gap_of(pk, rk, pair_type(SS_T_R, &ru->use[u], k, m));
                    if (mma_dep(pk, rk, (int)ru->use[u].pos) >= 0 && (g < 0 || g > mma_dep(pk, rk, (int)ru->use[u].pos))) g = mma_dep(pk, rk, (int)ru->use[u].pos);
                    if (g < 0) g = gap_fb(pk, p->grp, rk, r->grp, pair_type(SS_T_R, &ru->use[u], k, m));
                    if (how == SS_K_COUNTED) {
                        if (g < 0) g = rpure || mma ? any_gap(pk) : GAP_ANY;
                        else if (!mma) g = cap(g);
                    } else {
                        /* (a guess for what comes with a barrier: the table has no counts of ptxas's for these
                           that mean anything) */
                        g = how == SS_K_DRAIN ? 1 : 20;
                    }
                    if (g > best) best = g;
                }
    return seen ? best : 0;
}

/* The table's own gap for r reading what p wrote (ptxas's smallest, the accumulator of a product as mma_dep says),
   the largest over the registers they meet in: -1 if they meet in one the table has no pair for, 0 if in none.
   For the hazard checker (hazard.c): no guess, no cap, no fallback. */
int ss_gap_seen(const struct ss_gi *p, const struct ss_gi *r)
{
    const struct sass_ru *pu = &p->ru, *ru = &r->ru;
    int u, k, d, m, g, best = 0, unseen = 0;
    if (!p->ok || !r->ok) return 0;
    for (d = 0; d < pu->nd; d++)
        for (m = 0; m < pu->def[d].w; m++)
            for (u = 0; u < ru->nu; u++)
                for (k = 0; k < ru->use[u].w; k++) {
                    if (slot_of(&pu->def[d], m) != slot_of(&ru->use[u], k)) continue;
                    g = gap_of(p->key, r->key, pair_type(SS_T_R, &ru->use[u], k, m));
                    if (mma_dep(p->key, r->key, (int)ru->use[u].pos) >= 0 && (g < 0 || g > mma_dep(p->key, r->key, (int)ru->use[u].pos)))
                        g = mma_dep(p->key, r->key, (int)ru->use[u].pos);
                    if (g < 0) unseen = 1;
                    else if (g > best) best = g;
                }
    return best ? best : unseen ? -1 : 0;
}

int ss_gap_insn(const struct sass_insn *p, const struct sass_insn *r, int *kind)
{
    struct ss_gi gp, gr;
    ss_gap_prep(p, &gp);
    ss_gap_prep(r, &gr);
    return ss_gap_pair(&gp, &gr, kind);
}

/* What a forward branch owes the code at its target, start: every result on its way must be there when an
   instruction of the straight line there reads it or writes its register again, taking that the branch
   lets sb cycles pass and every instruction after it one at the least.  What nothing in that line touches
   before control flow comes (or 40 instructions) must be done with by then.  The stall this needs goes in
   front of the branch. */
struct imp {
    unsigned char w[NSLOT], r[NSLOT];
    unsigned pending, orphan;
};

static void settle(struct sched *c, int start, int sb, const struct sass_ru *rus, const unsigned char *ctls, int mmaanti, int bssy)
{
    static unsigned char done[NSLOT];
    struct sp_func *f = c->f;
    int i, d, u, k, n, s;
    memset(done, 0, sizeof done);
    for (i = start, d = 0; i < f->n && d < 40; i++, d++) {
        const struct sass_insn *in = &f->v[i].in;
        const struct sass_ru *ru = &rus[i];
        const char *nm;
        int key, what;
        if (in->cls < 0) break;
        nm = sass_classes[in->cls].name;
        if (ctls[i] && strncmp(nm, "NOP", 3) && !(bssy && !strncmp(nm, "BSSY", 4))) break;
        key = sched_key(in, &what);
        for (u = 0; u < ru->nu; u++)
            for (k = 0; k < ru->use[u].w; k++) {
                struct pend *q = &c->pd[s = slot_of(&ru->use[u], k)];
                if (done[s]) continue;
                if (q->told >= 0) want(c, q->told, -sb - d, q->oix);
                for (n = 0; n < q->n; n++) {
                    int mm = q->key[n] >= 0 && kmma[q->key[n]];
                    int g = gap_of(q->key[n], key, pair_type(SS_T_R, &ru->use[u], k, q->pk[n]));
                    if (g < 0) g = gap_fb(q->key[n], c->grp[q->ix[n]], key, c->grp[i], pair_type(SS_T_R, &ru->use[u], k, q->pk[n]));
                    g = g < 0 ? (mm ? any_gap(q->key[n]) : GAP_ANY) : mm ? g : cap(g);
                    want(c, q->t[n], g - sb - d, q->ix[n]);
                }
            }
        for (u = 0; u < ru->nd; u++)
            for (k = 0; k < ru->def[u].w; k++) {
                struct pend *q = &c->pd[s = slot_of(&ru->def[u], k)];
                if (done[s]) continue;
                if (q->told >= 0) want(c, q->told, -sb - d, q->oix);
                for (n = 0; n < q->n; n++) {
                    int mm = q->key[n] >= 0 && kmma[q->key[n]];
                    int g = gap_of(q->key[n], key, pair_type(SS_T_W, &ru->def[u], k, q->pk[n]));
                    g = g < 0 ? any_gap(q->key[n]) : mm ? g : cap(g);
                    want(c, q->t[n], g - sb - d, q->ix[n]);
                }
                if (q->rold >= 0) want(c, q->rold, -sb - d, q->roix);
                for (n = 0; n < q->rn; n++) {
                    int g = gap_of(q->rkey[n], key, pair_type(SS_T_A, &ru->def[u], k, q->rk[n]));
                    if (q->rkey[n] >= 0 && kmma[q->rkey[n]]) {
                        g = g < 0 ? anti_gap(q->rkey[n]) : g;
                        if (g < mmaanti) g = mmaanti;
                    } else if (g < 0 || g > ss_tab_anti) g = ss_tab_anti;
                    want(c, q->rt[n], g - sb - d, q->rix[n]);
                }
            }
        if (!(ru->flags & (SASS_RU_COND | SASS_RU_MAYDEF)))
            for (u = 0; u < ru->nd; u++)
                for (k = 0; k < ru->def[u].w; k++) done[slot_of(&ru->def[u], k)] = 1;
    }
    for (s = 0; s < NSLOT; s++) {
        struct pend *q = &c->pd[s];
        if (done[s]) continue;
        if (q->told >= 0) want(c, q->told, -sb - d, q->oix);
        for (n = 0; n < q->n; n++) want(c, q->t[n], any_gap(q->key[n]) - sb - d, q->ix[n]);
        if (q->rold >= 0) want(c, q->rold, -sb - d, q->roix);
        for (n = 0; n < q->rn; n++) want(c, q->rt[n], anti_gap(q->rkey[n]) - sb - d, q->rix[n]);
    }
}

/* ---- operand reuse flags ----
 * An instruction that reads a register in operand slot A, B or C (the class's "{rN?.reuse}" after the field) may keep
 * it in the slot's reuse cache for the warp's next instruction, which then does not read the register file for it:
 * ptxas sets the flag wherever the next instruction reads the same register in the same slot ("FFMA R7, R2.reuse, R7,
 * R2.reuse"), and an SM issuing independent arithmetic every cycle has the register file's ports as its limit. Set
 * when: the instruction does not yield (the flags are another field else), neither has a guard, the next one is not a
 * branch target (it may be reached from elsewhere), and the first does not write the register. */
static int reuse_field(const struct sass_class *c, int slot)
{
    char pat[8];
    const char *p;
    sprintf(pat, "{r%d?", slot);
    p = strstr(c->fmt, pat);
    if (!p) return -1;
    {
        /* (the operand's plain "{N}" field: the last one between the operand's start - a ',' or ' ' outside braces -
           and the flag, past conditional groups such as "{7?|}") */
        const char *q, *st = c->fmt;
        int depth = 0, k = -1;
        for (q = c->fmt; q < p; q++) {
            if (*q == '{') depth++;
            else if (*q == '}') depth--;
            else if (!depth && (*q == ',' || *q == ' ')) st = q + 1;
        }
        for (q = st; q < p; q++)
            if (q[0] == '{' && q[1] >= '0' && q[1] <= '9') {
                const char *e = q + 1;
                while (*e >= '0' && *e <= '9') e++;
                if (*e == '}') k = atoi(q + 1);
            }
        return k >= 0 && k < c->nf && c->f[k].kind == SASS_K_REG ? k : -1;
    }
}

static long set_reuse(struct sp_func *f)
{
    unsigned char *tg;
    long n = 0;
    int j, k, s;
    if (!getenv("SASS_REUSE")) return 0;
    {
        int mx = 0;
        unsigned char *tid;
        for (j = 0; j < f->n; j++) mx = f->v[j].id > mx ? f->v[j].id : mx;
        tid = (unsigned char *)calloc((size_t)mx + 1, 1);
        tg = (unsigned char *)calloc((size_t)f->n + 1, 1);
        for (j = 0; j < f->n; j++)
            if (f->v[j].tgt >= 0 && f->v[j].tgt <= mx) tid[f->v[j].tgt] = 1;
        for (k = 0; k < f->n; k++) tg[k] = f->v[k].id >= 0 && tid[f->v[k].id];
        free(tid);
    }
    for (j = 0; j + 1 < f->n; j++) {
        struct sass_insn *a = &f->v[j].in;
        const struct sass_insn *b = &f->v[j + 1].in;
        struct sass_ru ru;
        if (a->cls < 0 || b->cls < 0 || !a->noyield || tg[j + 1] || a->pg != 7 || b->pg != 7) continue;
        sass_roles(a, &ru);
        if (ru.flags & SASS_RU_UNSURE) continue;
        for (s = 0; s < 3; s++) {
            int fa = reuse_field(&sass_classes[a->cls], s), fb = reuse_field(&sass_classes[b->cls], s), r, d, w = 0;
            if (fa < 0 || fb < 0) continue;
            r = (int)a->f[fa];
            if (r == 255 || (int)b->f[fb] != r) continue;
            for (d = 0; d < ru.nd; d++)
                if (ru.def[d].kind == SASS_RK_R && r >= ru.def[d].n && r < ru.def[d].n + (ru.def[d].w ? ru.def[d].w : 1)) w = 1;
            if (w) continue;
            a->ex |= 1u << s;
            n++;
        }
    }
    free(tg);
    return n;
}

int ss_schedule(struct sp_func *f, long *nstalled)
{
    struct sched c;
    long ns = 0, rlo = 0, rhi = 0x7fffffff;
    int i, j, k, u;
    unsigned char wmask[NSLOT]; /* the barrier a register's producer holds, as a bit */
    unsigned char rmask[NSLOT]; /* the barriers its late readers hold */
    unsigned pending = 0;       /* barriers held by something not yet waited for */
    unsigned orphan = 0;        /* those of them that stand for no register (FENCE, a store's memory) */
    unsigned lastset = 0;       /* those the instruction before set */
    long bar_age[6];
    const char *bar_cls[6] = {0, 0, 0, 0, 0, 0};
    int bar_rw[6] = {0, 0, 0, 0, 0, 0}; /* (each barrier: held for a result 0 or 2, for the reading of operands 1) */
    int nobar = ss_sched_bar < 0 ? getenv("SASS_SCHED_NOBAR") != 0 : !ss_sched_bar; /* (the scheduler without the scoreboard) */
    unsigned resv = 0;          /* barriers that are not given out */
    /* Control flow that gets ptxas's common smallest stall count instead of the drain, once everything on its
       way has had its time and every barrier has been waited for.  Others (BREAK, BAR, MEMBAR ...) were not
       looked into; BSSY and the forward BRA are below. */
    const char *ctlstall = getenv("SASS_SCHED_CTL") ? getenv("SASS_SCHED_CTL") : "BRA,BSYNC,WARPSYNC,ENDCOLLECTIVE";
    int mmaanti = getenv("SASS_SCHED_MMAANTI") ? atoi(getenv("SASS_SCHED_MMAANTI")) : 8;
    const int mmaany = !getenv("SASS_SCHED_MMAANYGAP") || atoi(getenv("SASS_SCHED_MMAANYGAP"));
    int mmaldanti = getenv("SASS_SCHED_MMALDANTI") ? atoi(getenv("SASS_SCHED_MMALDANTI")) : 1;
    int sjoin = getenv("SASS_SCHED_NOJOIN") ? 0 : getenv("SASS_SCHED_JOIN") ? atoi(getenv("SASS_SCHED_JOIN")) : 2; /* (see below) */
    int shb = getenv("SASS_SCHED_NOSHB") == 0, shw = -1, shr = -1, shw_fr = 0, shfr = ss_new("SASS_SCHED_NOSHFR"); /* (the barriers the loads from shared memory share) */
    int gjoin = getenv("SASS_SCHED_GJOIN") ? atoi(getenv("SASS_SCHED_GJOIN")) : 1, shg_w = -1, shg_rd = 0, gjrd = !getenv("SASS_SCHED_NOGJOINRD");
    int ldord = 0;
    unsigned char *nobarld = 0;
    unsigned char *keep = (unsigned char *)calloc((size_t)f->n + 1, 1), *ctls;
    /* A forward BRA closes nothing: the barriers held go to its target with it (the instruction there that
       meets the register waits) and on along the line behind it, and the results on their way get what
       the code at the target needs of them (settle).  BSSY is an instruction like another that reads no
       register; the control flow behind it stays 4 cycles away (ptxas: BSSY S04 in front of a BRA, never
       less) or 8 (WARPSYNC).  ptxas does both: its branches hardly ever wait for a barrier.  Not at
       BSYNC, a branch backwards, WARPSYNC, ENDCOLLECTIVE: there everything is closed as before. */
    int nocarry = getenv("SASS_SCHED_NOCARRY") != 0, nobssy = getenv("SASS_SCHED_NOBSSY") != 0;
    int *ixof;
    double *missw = 0;
    struct imp **imps;
    long bssy_t = 0;
    int ymax = 11;
    int bssy_ix = -1;
    struct sass_ru *rus;

    const char *only = getenv("SASS_SCHED_ONLY"), *slow = getenv("SASS_SCHED_SLOW");
    unsigned char *oy = 0;
    int oyn = 0;

    tab_init();
    {
        /* SASS_SCHED_RANGE=lo:hi: only instructions lo .. hi-1 of each function may get stall counts (to
           find the one that breaks something) */
        const char *e = getenv("SASS_SCHED_RANGE");
        if (e) {
            /* (by hand: the shim is loaded into programs whose C library lacks what glibc's headers make of
               sscanf and strtol) */
            const char *q = e;
            for (rlo = 0; *q >= '0' && *q <= '9'; q++) rlo = rlo * 10 + (*q - '0');
            if (*q == ':')
                for (rhi = 0, q++; *q >= '0' && *q <= '9'; q++) rhi = rhi * 10 + (*q - '0');
        }
    }
    oy = getenv("SASS_SCHED_KEEPY") ? (unsigned char *)calloc((size_t)f->nextid + 1, 1) : 0;
    oyn = f->nextid;
    for (j = 0; j < f->n; j++) {
        struct sass_insn *in = &f->v[j].in;
        if (in->cls < 0) {
            raw_sched(in, 0);
            continue;
        }
        if (!nobar && (!strncmp(sass_classes[in->cls].name, "DEPBAR", 6) || !strncmp(sass_classes[in->cls].name, "LDGDEPBAR", 9))) {
            /* The copies that go on by themselves (LDGSTS) are counted in a barrier that LDGDEPBAR sets and
               DEPBAR names (SB0 in all that was seen): these two keep the barriers they have, and nothing
               else gets them. */
            keep[j] = (unsigned char)(1 | in->wbar << 1 | in->rbar << 4);
            resv |= 1u | (in->wbar < 6 ? 1u << in->wbar : 0) | (in->rbar < 6 ? 1u << in->rbar : 0);
        }
        {
            /* (reuse flags that are a field of the class: the fifth and sixth operands of OMMA and QMMA) */
            const char *p = sass_classes[in->cls].fmt;
            while ((p = strstr(p, "?.reuse}")) != 0) {
                const char *q = p;
                while (q > sass_classes[in->cls].fmt && q[-1] >= '0' && q[-1] <= '9') q--;
                if (q > sass_classes[in->cls].fmt && q[-1] == '{' && q < p && atoi(q) < sass_classes[in->cls].nf) in->f[atoi(q)] = 0;
                p++;
            }
        }
        if (oy && f->v[j].id >= 0 && f->v[j].id < oyn) oy[f->v[j].id] = (unsigned char)(in->noyield | (in->stall >= 1 && in->stall <= 15 ? 2 : 0));
        in->pm = 0;
        in->wbar = 7;
        in->rbar = 7;
        in->wait = 0;
        in->ex = 0;
        in->stall = 0;
        in->noyield = 0;
    }
    rus = (struct sass_ru *)calloc((size_t)f->n + 1, sizeof *rus);
    ctls = (unsigned char *)calloc((size_t)f->n + 1, 1);
    c.grp = (int *)malloc(((size_t)f->n + 1) * sizeof(int));
    if (getenv("SASS_SCHED_FB")) fb_max = atoi(getenv("SASS_SCHED_FB"));
    for (j = 0; j < f->n; j++) {
        ctls[j] = 1;
        c.grp[j] = groups_of(&f->v[j].in);
        if (f->v[j].in.cls >= 0) {
            sass_roles(&f->v[j].in, &rus[j]);
            ctls[j] = (unsigned char)is_control(&f->v[j].in, &rus[j]);
        }
    }
    ixof = (int *)malloc(((size_t)f->nextid + 1) * sizeof(int));
    for (j = 0; j <= f->nextid; j++) ixof[j] = -1;
    for (j = 0; j < f->n; j++)
        if (f->v[j].id >= 0 && f->v[j].id < f->nextid) ixof[f->v[j].id] = j;
    lw_ixof = ixof;
    if (!miss_env) miss_env = getenv("SASS_SCHED_MISSLOG") ? getenv("SASS_SCHED_MISSLOG") : "";
    missw = 0;
    if (*miss_env) {
        int t;
        missw = (double *)malloc(((size_t)f->n + 1) * sizeof *missw);
        for (j = 0; j < f->n; j++) missw[j] = 1;
        for (j = 0; j < f->n; j++)
            if (f->v[j].tgt >= 0 && f->v[j].tgt <= f->nextid && (t = ixof[f->v[j].tgt]) >= 0 && t <= j)
                for (; t <= j; t++) missw[t] *= 16;
    }
    /* Loads from shared memory (LDS, LDSM) bring their results in the order they were issued: what waits for one
       has all those before it too. A load needs no barrier of its own when the first instruction that reads its
       result also reads a later load's, and waits for that (ptxas: of ultra's conv kernels' 840 LDSM 430 have a
       barrier). Those that do get one each while there are some free, not the one the loads before them share:
       nwc's weight gradient kernel had every LDS of its products on one barrier, and each HMMA waited for all
       the loads issued so far. Where the first reader is not in the straight line (a branch, BAR, a label
       first), the load keeps its barrier. Only with SASS_SCHED_LDORDER: nwc's kernels measured even with it
       (k8 +2%, k5 -3%, within the noise). */
    ldord = getenv("SASS_SCHED_LDORDER") != 0 && !nobar;
    nobarld = (unsigned char *)calloc((size_t)f->n + 1, 1);
    if (ldord) {
        unsigned char *istgt = (unsigned char *)calloc((size_t)f->n + 1, 1);
        for (j = 0; j < f->n; j++)
            if (f->v[j].tgt >= 0 && f->v[j].tgt <= f->nextid && ixof[f->v[j].tgt] >= 0) istgt[ixof[f->v[j].tgt]] = 1;
        for (j = 0; j < f->n; j++) {
            const struct sass_insn *in = &f->v[j].in;
            int k2, d2, m2, u2, younger = 0, found = 0;
            if (in->cls < 0 || !shmem_ld(in) || !rus[j].nd || in->pg != 7) continue;
            for (k2 = j + 1; k2 < f->n && !found; k2++) {
                const struct sass_ru *r2 = &rus[k2];
                int reads = 0, writes = 0, ry = 0;
                if (istgt[k2] || ctls[k2]) break;
                for (u2 = 0; u2 < r2->nu; u2++)
                    for (m2 = 0; m2 < r2->use[u2].w; m2++)
                        for (d2 = 0; d2 < rus[j].nd; d2++) {
                            int q2;
                            for (q2 = 0; q2 < rus[j].def[d2].w; q2++)
                                if (slot_of(&r2->use[u2], m2) == slot_of(&rus[j].def[d2], q2)) reads = 1;
                        }
                for (u2 = 0; u2 < r2->nd; u2++)
                    for (m2 = 0; m2 < r2->def[u2].w; m2++)
                        for (d2 = 0; d2 < rus[j].nd; d2++) {
                            int q2;
                            for (q2 = 0; q2 < rus[j].def[d2].w; q2++)
                                if (slot_of(&r2->def[u2], m2) == slot_of(&rus[j].def[d2], q2)) writes = 1;
                        }
                if (reads) {
                    /* (does it read a later load's result too, one that is still on its way) */
                    int y;
                    for (y = j + 1; y < k2 && !ry; y++) {
                        if (f->v[y].in.cls < 0 || !shmem_ld(&f->v[y].in) || f->v[y].in.pg != 7) continue;
                        for (u2 = 0; u2 < r2->nu && !ry; u2++)
                            for (m2 = 0; m2 < r2->use[u2].w && !ry; m2++)
                                for (d2 = 0; d2 < rus[y].nd && !ry; d2++) {
                                    int q2;
                                    for (q2 = 0; q2 < rus[y].def[d2].w; q2++)
                                        if (slot_of(&r2->use[u2], m2) == slot_of(&rus[y].def[d2], q2)) ry = 1;
                                }
                    }
                    younger = ry;
                    found = 1;
                } else if (writes)
                    break;
            }
            if (found && younger) nobarld[j] = 1;
        }
        free(istgt);
    }
    imps = (struct imp **)calloc((size_t)f->n + 1, sizeof *imps);
    c.f = f;
    c.pd = (struct pend *)malloc(NSLOT * sizeof *c.pd);
    c.cs = (int *)malloc(((size_t)f->n + 1) * sizeof(int));
    c.fixed = (unsigned char *)calloc((size_t)f->n + 1, 1);
    c.ncs = 0;
    c.t = 0;
    clear_pend(&c);
    memset(wmask, 0, sizeof wmask);
    memset(rmask, 0, sizeof rmask);
    for (i = 0; i < 6; i++) bar_age[i] = 0;

    /* A result of a counted instruction is followed until its register is written again or control flow
       comes: a draining instruction in between changes nothing about it (it only adds time that is not
       counted).  Nothing is done at a label: every branch closes what is open, so control that arrives by
       a branch finds nothing on its way, and the counts are made for the path that falls into the label. */
    for (j = 0; j < f->n; j++) {
        struct sass_insn *in = &f->v[j].in;
        struct sass_ru ru;
        int isp = 0, isb = 0, ctl = 1, key = -1, nop = 0, need[3], nneed = 0, what = 0, ismma = 0, barpass = 0;
        int carry = 0, tix = -1, cstall = 0, rres = 0;
        unsigned w = 0, set = 0;
        c.j = j;
        ru = rus[j];
        if (imps[j]) {
            /* what the branches to here brought */
            for (i = 0; i < NSLOT; i++) {
                wmask[i] |= imps[j]->w[i];
                rmask[i] |= imps[j]->r[i];
            }
            pending |= imps[j]->pending;
            orphan |= imps[j]->orphan;
            free(imps[j]);
            imps[j] = 0;
        }
        if (in->cls >= 0) {
            key = sched_key(in, &what);
            ctl = ctls[j];
            /* BAR.SYNC with a number written out waits for none of the barriers held: what is on its way (loads and
               stores of shared memory, results of arithmetic) is waited for by its readers behind it, as ptxas has
               it - its BAR.SYNC never waits, with LDS and STS before it unfinished. It drained: recon's FFT column
               pass waited for all six at each of its five barriers. SASS_SCHED_BARDRAIN: as before */
            barpass = ctl && !nobar && !keep[j] && !ru.nu && !ru.nd && j >= rlo && j < rhi && !strncmp(sass_classes[in->cls].name, "BAR", 3) &&
                      !strstr(sass_classes[in->cls].name, "RED") && !getenv("SASS_SCHED_BARDRAIN");
            if (barpass)
                ctl = 0;
            isp = key >= 0 && ss_tab_keys[key].pure && !ctl && j >= rlo && j < rhi;
            /* (NOP, and what ptxas writes to pass time: an instruction under a guard that never holds) */
            nop = !nobar && !getenv("SASS_SCHED_NONOP") && (!strncmp(sass_classes[in->cls].name, "NOP", 3) || (in->pg == 7 && in->pg_not)) && j >= rlo && j < rhi;
            if (nop) ctl = 0;
            if (keep[j]) ctl = 1, isp = 0;
            /* With barriers, what is not counted and is no control flow holds one: a write barrier where
               ptxas gives the kind one, a read barrier.  Arithmetic that is not counted for want of
               readers seen (a write barrier does not hold its result: tried) is counted with the longest
               gap for every reader the table does not have.  What is not known at all drains. */
            isb = !nobar && !isp && !ctl && !nop && j >= rlo && j < rhi;
            /* (the table's mark for NOPs behind an instruction is not used: one rare shape of LDG.E.U8 has it) */
            rres = what >> 5 & 1;
            what &= 15;
            if ((is_double(in) && (strncmp(sass_classes[in->cls].name, "F2I", 3) || !ss_new("SASS_SCHED_F2IDRAIN"))) || hidden_reg(in)) what |= 16;
            if (what & 16) {
                /* Arithmetic of doubles: ptxas gives it a barrier and still lets some 50 cycles of NOPs pass
                   before what waits for it (the barrier seems not to hold from the start); there are no
                   NOPs to be had here, so it drains, which is known to do. */
                isb = isp = 0;
                what &= 15;
            }
            if (isb && !ru.nd && !ru.nu && (key < 0 || !(ss_tab_keys[key].bar & 1))) {
                /* (nothing of registers, and no barrier in ptxas's code: MEMBAR, CGAERRBAR, CCTL - as before) */
                isb = 0;
            } else if (isb && strstr(sass_classes[in->cls].name, "MMA")) {
                /* A matrix product takes a fixed time, and long (ptxas has 29 cycles between one and the
                   next that adds to it): counted with the largest gap the table has for every reader it
                   does not have; one the table does not know drains. */
                isb = 0;
                if (key >= 0 && kmax[key] && !getenv("SASS_SCHED_NOMMA")) isp = ismma = 1;
            } else if (isb && ru.nd && what == 1 && rres) {
                /* A result and no write barrier ever, but a read barrier often: the atomic addition that says
                   in a predicate whether it could be done (ATOM.E.ADD.F32 P0, RZ).  ptxas has the branch on
                   the predicate wait for the read barrier; counted as arithmetic with 15 cycles the
                   predicate was read too early (probe rd1).  The read barrier stands for the result. */
                rres = 2;
            } else if (isb && ru.nd && what == 1) {
                isb = 0;
                isp = !slow || listed(slow, sass_classes[in->cls].name);
            } else if (isb && ru.nd && what == 0 && key >= 0 && (ss_tab_keys[key].bar & 1 || (!strncmp(sass_classes[in->cls].name, "LDS", 3) && ss_new("SASS_SCHED_NOLDSUNK"))) && sass_classes[in->cls].name[0] == 'L' &&
                       !getenv("SASS_SCHED_NOLDBAR")) {
                /* A load the groups say nothing of, which ptxas gives a write barrier (LDSM.16.M88.2: 12,000 of them
                   drained in a 1500-kernel sample of nwc's cache, SASS_SCHED_UNTAB): it holds one, as the loads the
                   groups know do. SASS_SCHED_NOLDBAR. */
            } else if (isb && ru.nd && what == 0) {
                isb = 0;
            }
            if (isb && only && !listed(only, sass_classes[in->cls].name)) isb = 0;
            /* SASS_SCHED_UNTAB: each instruction with a register result that is not counted (no fixed latency
               from the table: it holds a barrier or drains), one line on stderr, "untab bar|drain CLASS TEXT"
               (the audit of what the table lacks) */
            if (missw && ru.nd && !isp && !ctl && !nop && !ismma && j >= rlo && j < rhi)
                miss_add(key >= 0 ? ss_tab_keys[key].name : sass_classes[in->cls].name, isb, key >= 0 && (ss_tab_keys[key].bar & 1), missw[j]);
            if (ru.nd && !isp && !ctl && !nop && !ismma && j >= rlo && j < rhi && getenv("SASS_SCHED_UNTAB")) {
                char tx[256];
                sass_print(in, 0, tx);
                fprintf(stderr, "untab %s %s %s key%d\n", isb ? "bar" : "drain", sass_classes[in->cls].name, tx, key);
            }
        }
        if (ctl && !nobar && in->cls >= 0 && key >= 0 && !keep[j] && j >= rlo && j < rhi && (ss_tab_keys[key].bar & 4) && ss_tab_keys[key].smin &&
            !(ru.flags & (getenv("SASS_SCHED_CTLF") ? SASS_RU_UNSURE : SASS_RU_UNSURE | SASS_RU_CALL | SASS_RU_RET | SASS_RU_EXIT))) {
            const char *nm = sass_classes[in->cls].name;
            if (!strcmp(ctlstall, "1") || listed(ctlstall, nm)) cstall = ss_tab_keys[key].smin;
            if (cstall && !nocarry && (!strncmp(nm, "BRA_947", 7) || !strncmp(nm, "BRA_1547", 8)) && f->v[j].tgt >= 0 && f->v[j].tgt < f->nextid &&
                (tix = ixof[f->v[j].tgt]) > j)
                carry = ru.nu ? 1 : 2;
        }
        if (ctl && !nobar && !nobssy && in->cls >= 0 && !keep[j] && j >= rlo && j < rhi && !strncmp(sass_classes[in->cls].name, "BSSY", 4) && !ru.nu && !ru.nd &&
            !(ru.flags & (SASS_RU_UNSURE | SASS_RU_CALL | SASS_RU_RET | SASS_RU_EXIT))) {
            if (bssy_ix >= 0) want(&c, bssy_t, 4, bssy_ix);
            in->stall = 1;
            c.cs[c.ncs++] = j;
            bssy_t = c.t;
            bssy_ix = j;
            c.t += 1;
            lastset = 0;
            continue;
        }
        if (ctl && bssy_ix >= 0) {
            want(&c, bssy_t, in->cls >= 0 && !strncmp(sass_classes[in->cls].name, "BRA", 3) ? 4 : 8, bssy_ix);
            bssy_ix = -1;
        }
        if (nop) {
            /* it does nothing and waits for nothing */
            in->stall = 1;
            c.cs[c.ncs++] = j;
            c.t += 1;
            lastset = 0;
            continue;
        }
        /* what it reads must be there */
        for (u = 0; u < ru.nu; u++)
            for (k = 0; k < ru.use[u].w; k++) {
                struct pend *q = &c.pd[slot_of(&ru.use[u], k)];
                if (q->told >= 0) want(&c, q->told, 0, q->oix);
                for (i = 0; i < q->n; i++) {
                    int g = gap_of(q->key[i], key, pair_type(SS_T_R, &ru.use[u], k, q->pk[i]));
                    if (mma_dep(q->key[i], key, (int)ru.use[u].pos) >= 0 && (g < 0 || g > mma_dep(q->key[i], key, (int)ru.use[u].pos)))
                        g = mma_dep(q->key[i], key, (int)ru.use[u].pos);
                    /* (a pair never seen: what the producer needs for its common readers will do for
                       arithmetic; a load reads its guard later than that - 13 where LOP3 sets it - so
                       anything else gets the longest gap) */
                    if (getenv("SASS_SCHED_LOG") && q->key[i] >= 0 && !ss_tab_keys[q->key[i]].pure)
                        fprintf(stderr, "PAIR %d\t%s\t->\t%s\n", g, ss_tab_keys[q->key[i]].name, key >= 0 ? ss_tab_keys[key].name : "?");
                    if (g < 0 && !nobar) g = gap_fb(q->key[i], c.grp[q->ix[i]], key, c.grp[j], pair_type(SS_T_R, &ru.use[u], k, q->pk[i]));
                    if (g < 0 && getenv("SASS_SCHED_LOG")) {
                        char t1[300], t2[300];
                        sass_print(&f->v[q->ix[i]].in, 0, t1);
                        sass_print(in, 0, t2);
                        fprintf(stderr, "UNSEEN %d\t%s\t->\t%s\n", ru.use[u].pos, t1, t2);
                    }
                    if (g < 0 && isp && q->key[i] >= 0 && ss_tab_keys[q->key[i]].pure && setp_like(ss_tab_keys[q->key[i]].name) && key >= 0 &&
                        setp_like(ss_tab_keys[key].name) && !getenv("SASS_SCHED_NOPAND"))
                        g = 6; /* (a comparison that ANDs in the predicate another one made: ptxas has ISETP read SEL's
                                  predicate at 5; any_gap is the branch's 13 and 2, and a chain of four bounds checks of
                                  nwc's weight gradient kernel had 15 cycles between each two) */
                    /* (and a matrix product's operand from counted arithmetic: the producer's full latency and 2, as
                       for arithmetic - of the table's 1,055 such pairs ptxas left the gap less the producer's full
                       latency at a median of -3 to 2 by operand; 15 here had nwc's attention backward wait 15 cycles
                       before each product whose B half or scale a MOV or LEA had just made, and its accumulators'
                       CS2R. SASS_SCHED_MMAANYGAP=0: 15, as before) */
                    g = g >= 0 ? g : (isp && (!ismma || mmaany)) || nobar || kmma[q->key[i] < 0 ? ss_tab_nkeys : q->key[i]] ? any_gap(q->key[i]) : GAP_ANY;
                    want(&c, q->t[i], q->key[i] >= 0 && kmma[q->key[i]] ? g : cap(g), q->ix[i]);
                }
            }
        /* what it writes must have been written by those before it, and read by those that read it */
        for (u = 0; u < ru.nd; u++)
            for (k = 0; k < ru.def[u].w; k++) {
                struct pend *q = &c.pd[slot_of(&ru.def[u], k)];
                int alsoread = 0, u2, k2, skipw = 0;
                if (q->told >= 0) want(&c, q->told, 0, q->oix);
                /* (what it also reads is there before it issues, by the gap above: its own write comes later than
                   the one before. The WAW gap of a pair never seen is any_gap, 15: "ISETP.GE.AND P0, PT, R2, RZ, P0"
                   after another that wrote P0 waited so. SASS_SCHED_NORAWAW) */
                for (u2 = 0; u2 < ru.nu && !alsoread; u2++)
                    for (k2 = 0; k2 < ru.use[u2].w; k2++)
                        if (slot_of(&ru.use[u2], k2) == slot_of(&ru.def[u], k)) alsoread = 1;
                if (alsoread && isp && !getenv("SASS_SCHED_NORAWAW")) {
                    for (i = 0; i < q->n; i++)
                        if (q->key[i] < 0 || !ss_tab_keys[q->key[i]].pure) break;
                    skipw = i == q->n;
                }
                for (i = 0; i < q->n && !skipw; i++) {
                    int g = gap_of(q->key[i], key, pair_type(SS_T_W, &ru.def[u], k, q->pk[i]));
                    /* (two counted writers of a register, a pair never seen: the second's result is to come after the
                       first's, so the first's full latency less the second's and one - not any_gap's 15: an FSEL that read
                       ISETP's predicate stalled 10 so that the next ISETP to write it was 15 behind the first, 40 FSELs
                       of a mask in qcf1c's attention backward where ptxas has 1. SASS_SCHED_NOWAWPURE) */
                    if (g < 0 && isp && key >= 0 && q->key[i] >= 0 && ss_tab_keys[q->key[i]].pure && !kmma[q->key[i]] && ss_new("SASS_SCHED_NOWAWPURE") &&
                        (!getenv("SASS_SCHED_WAWPRED") || ru.def[u].kind == SASS_RK_P)) {
                        g = ss_tab_keys[q->key[i]].full - ss_tab_keys[key].full + 1;
                        if (g < 1) g = 1;
                    }
                    g = g < 0 ? any_gap(q->key[i]) : g;
                    /* (the product that adds to the accumulator in place writes it again: no sooner than it may read it) */
                    if (alsoread && mma_dep(q->key[i], key, 64) >= 0 && g > mma_dep(q->key[i], key, 64)) g = mma_dep(q->key[i], key, 64);
                    want(&c, q->t[i], q->key[i] >= 0 && kmma[q->key[i]] ? g : cap(g), q->ix[i]);
                }
                if (q->rold >= 0) want(&c, q->rold, 0, q->roix);
                for (i = 0; i < q->rn; i++) {
                    int g = gap_of(q->rkey[i], key, pair_type(SS_T_A, &ru.def[u], k, q->rk[i])), i2, waited = 0;
                    /* (a reader that also wrote it, whose write this one waited for above as it reads it too, read it
                       before its own write: "FFMA R2, R2, R3, R3" after another took the unseen pair's anti gap, 5,
                       where the dependence is 4 - every accumulating chain a cycle an instruction longer than
                       ptxas's on sm_86, measured with bench/gpu/lat. SASS_SCHED_NOANTIRAW) */
                    if (alsoread && !(q->rkey[i] >= 0 && kmma[q->rkey[i]]) && !getenv("SASS_SCHED_NOANTIRAW"))
                        for (i2 = 0; i2 < q->n; i2++)
                            if (q->ix[i2] == q->rix[i]) waited = 1;
                    if (waited) continue;
                    if (q->rkey[i] >= 0 && kmma[q->rkey[i]]) {
                        /* A matrix product reads its operands for 8 cycles: every arithmetic writer ptxas lets
                           follow one has that gap or a few have less - where the product does not read the
                           register, the roles take every operand for four registers - and 6 was wrong on
                           the device.  A load may follow at once (ptxas has LDSM into the fragment's own
                           registers the cycle after): its result comes later than that. */
                        g = g < 0 ? anti_gap(q->rkey[i]) : g;
                        if (g < mmaanti && !(isb && ru.nd)) g = mmaanti;
                        /* (and does: what was 10 here, anti_gap's, put 10 cycles after each HMMA whose fragment's
                           next LDSM followed it - ptxas has 1. SASS_SCHED_MMALDANTI=n: n, 0 as before) */
                        if (isb && ru.nd && mmaldanti > 0 && g > mmaldanti) g = mmaldanti;
                        want(&c, q->rt[i], g, q->rix[i]);
                        continue;
                    }
                    /* (a counted reader and a counted writer, a pair never seen: the reader has its operands at issue
                       and the writer's result comes its latency later - ptxas has 1 behind the comparisons of a mask's
                       ISETP chain, the table's fallback put 5 after each. SASS_SCHED_NOANTIPURE) */
                    else if (g < 0 && isp && key >= 0 && q->rkey[i] >= 0 && ss_tab_keys[q->rkey[i]].pure && ss_tab_keys[key].full >= 4 &&
                             ss_new("SASS_SCHED_NOANTIPURE"))
                        want(&c, q->rt[i], 1, q->rix[i]);
                    else want(&c, q->rt[i], g < 0 || g > ss_tab_anti ? ss_tab_anti : g, q->rix[i]);
                }
            }
        if (carry) settle(&c, tix, cstall, rus, ctls, mmaanti, !nobssy);
        /* A branch back (a loop's): its target's instructions are placed already and wait for no barrier this one
           holds, so those held are waited for here as at all control flow (below); but what is counted needs only
           the time its readers there are away, as behind a forward branch, not all a result can need - the last
           FFMA of an 8 by 8 loop waited 8 cycles in front of the branch (lat's thr_ffma), ptxas's none.
           SASS_SCHED_NOBACKSETTLE */
        else if (ctl && cstall && !nobar && in->cls >= 0 && !keep[j] && j >= rlo && j < rhi && (!strncmp(sass_classes[in->cls].name, "BRA_947", 7) || !strncmp(sass_classes[in->cls].name, "BRA_1547", 8)) &&
                 f->v[j].tgt >= 0 && f->v[j].tgt < f->nextid && ixof[f->v[j].tgt] >= 0 && ixof[f->v[j].tgt] <= j && !getenv("SASS_SCHED_NOBACKSETTLE")) {
            settle(&c, ixof[f->v[j].tgt], cstall, rus, ctls, mmaanti, !nobssy);
            /* (and the code behind it, where it falls through, as at any branch: settle of it too) */
            if (j + 1 < f->n) settle(&c, j + 1, cstall, rus, ctls, mmaanti, !nobssy);
            for (i = 0; i < NSLOT; i++) {
                struct pend *q = &c.pd[i];
                if (q->told >= 0) want(&c, q->told, 0, q->oix);
                if (q->rold >= 0) want(&c, q->rold, 0, q->roix);
            }
            ctl = 2; /* (closed: below) */
        }
        if (ctl == 1 && !carry) {
            /* control flow: everything on its way gets all the time a result can need */
            for (i = 0; i < NSLOT; i++) {
                struct pend *q = &c.pd[i];
                if (q->told >= 0) want(&c, q->told, 0, q->oix);
                for (k = 0; k < q->n; k++) want(&c, q->t[k], any_gap(q->key[k]), q->ix[k]);
                if (q->rold >= 0) want(&c, q->rold, 0, q->roix);
                for (k = 0; k < q->rn; k++) want(&c, q->rt[k], anti_gap(q->rkey[k]), q->rix[k]);
            }
        }
        /* Barriers (the scoreboard). An instruction that is not counted holds a write barrier until its
           result is there, if it has one, and a read barrier until it has read its operands, if ptxas gives
           its kind one often (stores, loads from global memory) or it is not known well; what reads or
           writes the result waits for the one, what writes an operand for the other. A write barrier of
           an instruction without a result (FENCE) is waited for by the next instruction that is not
           counted. Control flow and what has no class wait for all that are held. A barrier that has been
           waited for holds nothing any more. */
        if (in->cls >= 0) {
            for (u = 0; u < ru.nu; u++)
                for (k = 0; k < ru.use[u].w; k++) w |= wmask[slot_of(&ru.use[u], k)];
            for (u = 0; u < ru.nd; u++)
                for (k = 0; k < ru.def[u].w; k++) w |= wmask[slot_of(&ru.def[u], k)] | rmask[slot_of(&ru.def[u], k)];
            if (isb) w |= orphan;
            /* (BSYNC waits for none of them, with SASS_SCHED_BSYNCOPEN: what a load before it brings is waited
               for by who reads it, as behind a forward branch's target - ptxas has a barrier held across 115
               of the 223 BSYNC of ufsm's forward kernel and two of them wait for one) */
            if (!(isp || isb) && !carry && !barpass && !(!getenv("SASS_SCHED_BSYNCCLOSE") && !strncmp(sass_classes[in->cls].name, "BSYNC", 5))) w |= pending;
            if (!nobar && !isp && !isb && !nop && !keep[j] && ru.nu && j >= rlo && j < rhi &&
                (!ctl || !strncmp(sass_classes[in->cls].name, "BAR", 3)) && late_writer(f, j, rus, ctls))
                need[nneed++] = 1; /* (what drains reads late too: a barrier named by a register, a sum of doubles) */
            if (isb) {
                int kb = key >= 0 ? ss_tab_keys[key].bar : 0;
                if (rres == 2) need[nneed++] = 1;
                else if (ru.nd && nobarld[j]) ;                                   /* (a later load's barrier stands for it) */
                else if (ru.nd) need[nneed++] = 0;                                /* its result */
                else if (kb & 1) need[nneed++] = 2;                               /* a write barrier for no register */
                if (rres != 2 && late_writer(f, j, rus, ctls)) need[nneed++] = 1;
            }
            if (!strncmp(sass_classes[in->cls].name, "LDTM", 4)) {
                /* (LDTM reads its address, a uniform register, at issue: ptxas never gives it a read barrier,
                   and the B300 takes one for an illegal instruction - nvdisasm: "unrecognized operation for
                   functional unit uC") */
                int o = 0;
                for (i = 0; i < nneed; i++)
                    if ((need[i] & 15) != 1) need[o++] = need[i];
                nneed = o;
            }
            for (i = 0; i < nneed; i++) {
                int b = 0;
                /* A load from shared memory takes the barrier the load from shared memory before it holds, while
                   nothing has waited for that one: a barrier counts (up at issue, down when the result is there),
                   so who waits for it waits for both. ptxas gives only the last load of a run a barrier at all
                   (of ultra's conv kernels' 840 LDSM 430 have one, and none a read barrier); here every load had
                   one or two of its own, a batch of four fragments and their scales held more than the six there
                   are, and the oldest was waited for where it was not needed yet. SASS_SCHED_NOSHB: as before. */
                int shl = shb && !ldord && !strncmp(sass_classes[in->cls].name, "LDS", 3) && (need[i] & 15) < 2;
                /* Loads from global memory share one result barrier the same way while nothing has waited for it
                   (SASS_SCHED_GJOIN=0: not), as ptxas's 48 loads of nwc's flash attention's key tile all set W5:
                   each had a barrier of its own, the six ran out and the oldest load was waited for 24 cycles after
                   it was issued; nwc's winding encoder 1051 -> 1021 ms a cube, the GN U-Nets within 1% */
                int shg = gjoin && !ldord && !strncmp(sass_classes[in->cls].name, "LDG", 3) && (need[i] & 15) == 0;
                int *sh = shg ? &shg_w : (need[i] & 15) == 1 ? &shr : &shw, gfr = shg && gjrd ? first_reader(f, j, rus) : 0;
                int fr, fb, frnew = 0;
                shl |= shg;
                /* (a global load joins the loads' shared barrier only if none of those is read before it is: else
                   their reader waits for this load too, issued just before it - mega2 a4's "map out 32 red" loop
                   read the first loads of a round after the last ones were issued, all on one barrier: 14.6 ms
                   against 7.1 where a wait had happened to split them. SASS_SCHED_NOGJOINRD: joins as before) */
                /* (a shared load not when a load already on it is wanted before this one is and another barrier is
                   free: who waits for that load would wait for this one too - QMMA waited 31 cycles for an LDS.U8 that
                   was read 40 instructions later, in qcf1c's attention backward, where ptxas took another barrier.
                   SASS_SCHED_NOSHFR: as before) */
                fr = shl && !shg && (need[i] & 15) == 0 && shfr && !(getenv("SASS_SCHED_SHFRNOM") && !strncmp(sass_classes[in->cls].name, "LDSM", 4)) ? first_use(f, j, rus, ctls) : -1;
                if (fr >= 0 && sh == &shw && shw >= 0 && shw_fr < fr) {
                    fb = 0;
                    while (fb < 6 && ((pending & ~w) | set | resv) >> fb & 1) fb++;
                    if (fb < 6) shl = 0, frnew = 1;
                }
                if (shl && *sh >= 0 && (pending & ~w) >> *sh & 1 && !((set | resv) >> *sh & 1) && (!shg || !gjrd || shg_rd >= gfr)) {
                    b = *sh;
                    if (fr >= 0 && sh == &shw && fr < shw_fr) shw_fr = fr;
                    set |= 1u << b;
                    need[i] |= b << 4;
                    if (shg && gjrd)
                        shg_rd = gfr;
                    continue;
                }
                while (b < 6 && ((pending & ~w) | set | resv) >> b & 1) b++;
                if (b == 6 && sjoin) {
                    /* All six are held: the youngest that an instruction of the same kind set last (LDG with
                       LDG, LDL with LDL) is shared - a barrier counts, so who waits for it waits for both - and
                       nothing waits here. Waiting for the oldest held the third and later loads of each staging
                       group of ultra's conv kernels, whose results are read only after the tile's products
                       (7500 stall samples each in conv_k<1,3>); with loads of another kind (LDS, S2R) the
                       forward kernels lost a little. A read barrier joins a read barrier (of any kind: reading operands
                       takes a few cycles), a result's only a result's of the same kind: an LDG's read barrier on a barrier that held an earlier LDG's result made the next
                       write of the address register wait for that load's data (nwc's flash attention, its 48 key and
                       value loads a tile prefetched for the next: waited for 24 cycles after issue against ptxas's
                       970). SASS_SCHED_NOJOIN: the oldest is waited for, as before;
                       SASS_SCHED_JOIN=1: the youngest of any kind. */
                    int o = -1;
                    for (b = 0; b < 6; b++)
                        if (!((set | resv) >> b & 1) && (pending & ~w) >> b & 1 && (o < 0 || bar_age[b] > bar_age[o]) &&
                            (sjoin < 2 || (bar_rw[b] == 1 && (need[i] & 15) == 1) ||
                             (bar_rw[b] != 1 && (need[i] & 15) != 1 && bar_cls[b] && !strncmp(bar_cls[b], sass_classes[in->cls].name, 3))))
                            o = b;
                    b = o >= 0 ? o : 6;
                }
                if (b == 6) {
                    /* all six are held: the oldest is waited for and taken */
                    int o = -1;
                    for (b = 0; b < 6; b++)
                        if (!((set | resv) >> b & 1) && (o < 0 || bar_age[b] < bar_age[o])) o = b;
                    if (gjoin && o >= 0 && b == 6 && o == shg_w) {
                        /* (not the global loads' shared result barrier, if another will do: it holds loads a
                           prefetch wants waited for an iteration later) */
                        int o2 = -1;
                        for (b = 0; b < 6; b++)
                            if (b != shg_w && !((set | resv) >> b & 1) && (o2 < 0 || bar_age[b] < bar_age[o2])) o2 = b;
                        if (o2 >= 0) o = o2;
                    }
                    b = o;
                    w |= 1u << b;
                }
                set |= 1u << b;
                need[i] |= b << 4;
                if (shl || frnew) *sh = b;
                if ((shl || frnew) && sh == &shw && fr >= 0) shw_fr = fr;
                if (shg && gjrd) shg_rd = gfr;
            }
            if (keep[j]) {
                /* (it waits for all of ours, and for its own if it is DEPBAR, which says that itself) */
                in->wbar = keep[j] >> 1 & 7;
                in->rbar = keep[j] >> 4 & 7;
            }
            if (w) {
                if (shw >= 0 && w >> shw & 1) shw = -1;
                if (shr >= 0 && w >> shr & 1) shr = -1;
                if (shg_w >= 0 && w >> shg_w & 1) shg_w = -1;
                in->wait = w;
                for (i = 0; i < NSLOT; i++) {
                    wmask[i] &= (unsigned char)~w;
                    rmask[i] &= (unsigned char)~w;
                }
                pending &= ~w;
                orphan &= ~w;
                /* (a barrier set with stall 1 and waited for by the very next instruction is reported not
                   to hold: blackwell-isa's measurement, not repeated here; 2 costs little) */
                if ((w & lastset) && f->v[j - 1].in.stall == 1) add_stall(&c, 1, j - 1);
            }
        }
        if (in->cls < 0 && pending) {
            /* an instruction the tables have no class for: what it reads is not known, it waits for all */
            raw_sched(in, pending);
            memset(wmask, 0, sizeof wmask);
            memset(rmask, 0, sizeof rmask);
            if (lastset && f->v[j - 1].in.stall == 1) add_stall(&c, 1, j - 1);
            pending = orphan = 0;
        }
        lastset = 0;
        for (i = 0; i < nneed; i++) {
            int b = need[i] >> 4;
            pending |= 1u << b;
            bar_age[b] = j + 1;
            bar_cls[b] = in->cls >= 0 ? sass_classes[in->cls].name : 0;
            bar_rw[b] = need[i] & 15;
            lastset |= 1u << b;
            if ((need[i] & 15) == 1) {
                in->rbar = (unsigned)b;
                for (u = 0; u < ru.nu; u++)
                    for (k = 0; k < ru.use[u].w; k++) rmask[slot_of(&ru.use[u], k)] |= (unsigned char)(1u << b);
            } else {
                in->wbar = (unsigned)b;
                if ((need[i] & 15) == 2) orphan |= 1u << b;
            }
        }
        if (carry) {
            struct imp *m = imps[tix];
            if (!m) m = imps[tix] = (struct imp *)calloc(1, sizeof *m);
            for (i = 0; i < NSLOT; i++) {
                m->w[i] |= wmask[i];
                m->r[i] |= rmask[i];
            }
            m->pending |= pending;
            m->orphan |= orphan;
            in->stall = (unsigned)cstall;
            if (carry == 2) {
                /* (nothing falls through it) */
                clear_pend(&c);
                c.ncs = 0;
                memset(wmask, 0, sizeof wmask);
                memset(rmask, 0, sizeof rmask);
                pending = orphan = 0;
            } else {
                c.cs[c.ncs++] = j;
            }
            c.t += cstall;
            continue;
        }
        if (ctl) {
            clear_pend(&c);
            c.ncs = 0;
            if (cstall) in->stall = (unsigned)cstall;
            continue;
        }
        if (!(isp || isb)) {
            /* it drains: its result is there when the next instruction issues */
            for (u = 0; u < ru.nd; u++)
                for (k = 0; k < ru.def[u].w; k++)
                    if (!(ru.flags & (SASS_RU_COND | SASS_RU_MAYDEF))) {
                        struct pend *q = &c.pd[slot_of(&ru.def[u], k)];
                        q->n = 0;
                        q->told = -1;
                    }
            /* (the next instruction issues a cycle later at the least; how long a drain really takes is
               not relied on) */
            c.t += 1;
            continue;
        }
        /* (what is not plain arithmetic never gets less than ptxas's smallest: REDG has 4, a matrix product 8) */
        in->stall = key >= 0 && !ss_tab_keys[key].pure && ss_tab_keys[key].smin > 1 ? ss_tab_keys[key].smin : 1;
        ns++;
        c.cs[c.ncs++] = j;
        for (u = 0; u < ru.nd; u++)
            for (k = 0; k < ru.def[u].w; k++) {
                struct pend *q = &c.pd[slot_of(&ru.def[u], k)];
                if (!(ru.flags & (SASS_RU_COND | SASS_RU_MAYDEF))) {
                    q->n = 0;
                    q->told = -1;
                }
                if (isb) {
                    unsigned bb = rres == 2 ? in->rbar : in->wbar;
                    wmask[slot_of(&ru.def[u], k)] = (unsigned char)(bb < 6 ? 1u << bb : 0);
                    continue;
                }
                if (q->n == NPEND) {
                    /* the oldest is only known by its time from here on */
                    if (q->t[0] + any_gap(q->key[0]) > q->told) {
                        q->told = q->t[0] + any_gap(q->key[0]);
                        q->oix = q->ix[0];
                    }
                    for (i = 1; i < NPEND; i++) {
                        q->key[i - 1] = q->key[i];
                        q->ix[i - 1] = q->ix[i];
                        q->t[i - 1] = q->t[i];
                        q->pk[i - 1] = q->pk[i];
                    }
                    q->n--;
                }
                q->key[q->n] = key;
                q->ix[q->n] = j;
                q->t[q->n] = c.t;
                q->pk[q->n] = (unsigned char)k;
                q->n++;
                pend_active(&c, q);
            }
        for (u = 0; u < ru.nu; u++)
            for (k = 0; k < ru.use[u].w; k++) {
                struct pend *q = &c.pd[slot_of(&ru.use[u], k)];
                if (q->rn && q->rix[q->rn - 1] == j) continue;
                if (in->rbar != 7) continue; /* (who writes it waits for the barrier) */
                if (q->rn == NPEND) {
                    if (q->rt[0] + anti_gap(q->rkey[0]) > q->rold) {
                        q->rold = q->rt[0] + anti_gap(q->rkey[0]);
                        q->roix = q->rix[0];
                    }
                    for (i = 1; i < NPEND; i++) {
                        q->rkey[i - 1] = q->rkey[i];
                        q->rix[i - 1] = q->rix[i];
                        q->rt[i - 1] = q->rt[i];
                        q->rk[i - 1] = q->rk[i];
                    }
                    q->rn--;
                }
                q->rkey[q->rn] = key;
                q->rix[q->rn] = j;
                q->rt[q->rn] = c.t;
                q->rk[q->rn] = (unsigned char)k;
                q->rn++;
                pend_active(&c, q);
            }
        c.t += in->stall;
    }
    if (getenv("SASS_SCHED_XADD")) {
        /* (to measure with: SASS_SCHED_XADD=n or n,MNEMONIC... adds n to the stall counts, of those instructions) */
        const char *e = getenv("SASS_SCHED_XADD");
        unsigned n = 0;
        for (; *e >= '0' && *e <= '9'; e++) n = n * 10 + (unsigned)(*e - '0');
        for (j = 0; j < f->n; j++) {
            struct sass_insn *in = &f->v[j].in;
            if (in->cls < 0 || in->stall < 1 || (*e == ',' && !listed(e + 1, sass_classes[in->cls].name))) continue;
            in->stall = in->stall + n > 15 ? 15 : in->stall + n;
        }
    }
    /* The barriers of the whole block (BAR.SYNC, BAR.RED, BAR.ARV), DEPBAR and LDGDEPBAR do not drain: they wait
       by themselves for what they are there to wait for, and ptxas gives them the stall count of an
       instruction that reads no register - BAR.SYNC 1 in 681 of 1,390, DEPBAR.LE 4 always, LDGDEPBAR 1 - which
       is the smallest the table has for each. Drained, the instruction stops the warp for a round of the
       pipeline at every k-step of ultra's weight-gradient products and at every chunk of a convolution: the
       driver's code under this scheduler, weight-gradient products 1.108 -> 1.022 of its own time, conv
       forward 1.138 -> 1.113. SASS_SCHED_BARDRAIN: as before. */
    if (!getenv("SASS_SCHED_BARDRAIN"))
        for (j = 0; j < f->n; j++) {
            struct sass_insn *in = &f->v[j].in;
            const char *n = in->cls >= 0 ? sass_classes[in->cls].name : "";
            int what = 0, key;
            if (in->stall || (strncmp(n, "BAR_", 4) && strncmp(n, "DEPBAR", 6) && strncmp(n, "LDGDEPBAR", 9))) continue;
            /* (SASS_SCHED_BARS=letters: only these - s BAR, d DEPBAR, l LDGDEPBAR; unset or 1: all) */
            if (getenv("SASS_SCHED_BARS") && !strchr(getenv("SASS_SCHED_BARS"), '1') &&
                !strchr(getenv("SASS_SCHED_BARS"), !strncmp(n, "BAR_", 4) ? 's' : !strncmp(n, "DEPBAR", 6) ? 'd' : 'l')) continue;
            key = tab_key(in, &what);
            in->stall = key >= 0 && ss_tab_keys[key].smin > 1 ? ss_tab_keys[key].smin : 1;
            /* (LDGDEPBAR sets the barrier DEPBAR.LE SB0 names: ptxas's always has W0, px's came without and
               drained) */
            if (!strncmp(n, "LDGDEPBAR", 9) && in->wbar == 7) in->wbar = 0;
            /* A barrier of the block takes effect some cycles after it is issued: what the warp issues in
               the cycles after it runs before the other warps have arrived. ptxas has 6 cycles or more from
               every BAR.SYNC to the next instruction that reads or writes memory or may leave (17 of 17 in
               ultra's modules exactly 6); with 1 or 2, the loss kernel's tree sum read r[] before the other
               warps had stored it (on the dev machine's RTX 5060 Ti; an RTX PRO 6000 MIG slice ran the loss test five
               times right with every gap from 1 to 6). SASS_SCHED_BARGAP=n: n cycles, default 6. */
            if (!strncmp(n, "BAR_", 4)) {
                int q, sum = (int)in->stall, need = getenv("SASS_SCHED_BARGAP") ? atoi(getenv("SASS_SCHED_BARGAP")) : 6;
                for (q = j + 1; q < f->n && sum < need; q++) {
                    const struct sass_insn *nx = &f->v[q].in;
                    const char *m = nx->cls >= 0 ? sass_classes[nx->cls].name : "";
                    if (nx->cls < 0 || f->v[q].tgt >= 0 || !strncmp(m, "LD", 2) || !strncmp(m, "ST", 2) || !strncmp(m, "ATOM", 4) || !strncmp(m, "RED", 3) || !strncmp(m, "EXIT", 4) ||
                        !strncmp(m, "BR", 2) || !strncmp(m, "RET", 3) || !strncmp(m, "CALL", 4) || !strncmp(m, "JM", 2) || !strncmp(m, "BAR", 3) || !strncmp(m, "B2R", 3) || !strncmp(m, "WARPSYNC", 8))
                        break;
                    sum += (int)nx->stall;
                }
                if (sum < need) in->stall += (unsigned)(need - sum);
            }
        }
    /* the form of the yield bit ptxas uses: set for stall counts 1 to 11 */
    {
        const char *e = getenv("SASS_SCHED_YIELD");
        if (e && *e >= '0' && *e <= '9') ymax = e[1] ? 10 + (e[1] - '0') : *e - '0';
    }
    for (j = 0; j < f->n; j++) {
        struct sass_insn *in = &f->v[j].in;
        if (in->cls >= 0) in->noyield = in->stall >= 1 && in->stall <= (unsigned)ymax;
        /* (SASS_SCHED_KEEPY: the yield bit the instruction came with, where nothing was put in - to measure with) */
        if (in->cls >= 0 && oy && f->v[j].id >= 0 && f->v[j].id < oyn && (oy[f->v[j].id] & 2) && in->stall >= 1 && in->stall <= 11) in->noyield = oy[f->v[j].id] & 1;
    }
    free(oy);
    set_reuse(f);
    if (nstalled) *nstalled += ns;
    for (j = 0; j <= f->n; j++) free(imps[j]);
    free(imps);
    free(ixof);
    if (missw && miss_n) miss_dump();
    free(missw);
    free(c.grp);
    if (getenv("SASS_SCHED_LOG")) fprintf(stderr, "unseen read pairs taken from: reader's shapes %ld, producer's shapes %ld, both %ld, the mnemonics %ld; nothing %ld\n", fb_n[1], fb_n[2], fb_n[3], fb_n[4], fb_n[5]);
    free(c.pd);
    free(c.cs);
    free(c.fixed);
    free(keep);
    free(nobarld);
    free(rus);
    free(ctls);
    if (getenv("SASS_HAZARD") && *getenv("SASS_HAZARD") && strcmp(getenv("SASS_HAZARD"), "0")) {
        /* the static check of what was just set (hazard.c) */
        int nv = ss_hazard(f, stderr, getenv("SASS_HAZARD_NAME"));
        if (nv && !strcmp(getenv("SASS_HAZARD"), "fail")) {
            fprintf(stderr, "hazard: %d violations, SASS_HAZARD=fail\n", nv);
            abort();
        }
    }
    return 0;
}

/* The same for instructions that never were in a cubin: n of them, tgt[i] the index of the instruction
   that i's pc-relative operand names, or -1 (px_cc.h, struct px_code). */
int ss_schedule_insns(struct sass_insn *in, const int *tgt, int n, long *nstalled)
{
    struct sp_func f;
    int i, r;
    memset(&f, 0, sizeof f);
    f.v = (struct sp_ins *)calloc((size_t)n + 1, sizeof *f.v);
    f.n = f.cap = n;
    f.nextid = n;
    for (i = 0; i < n; i++) {
        f.v[i].in = in[i];
        f.v[i].id = i;
        f.v[i].tgt = tgt ? tgt[i] : -1;
        f.v[i].relf = -1;
        f.v[i].old = -1;
        if (in[i].cls < 0) f.nraw++;
    }
    r = ss_schedule(&f, nstalled);
    for (i = 0; i < n; i++) in[i] = f.v[i].in;
    free(f.v);
    return r;
}

/* what tab_init worked out from each table, kept while another one is used: 0 sm_120's, 1 sm_8x's, 2 sm_10x's */
static struct tabst {
    const struct ss_tkey *keys;
    int *th, thcap, ntg, ntb, ntm, *kg1, *kg2;
    struct grp *tg, *tb, *tm;
    unsigned char *kmax, *kamax, *kmma;
    struct fbe *fbt;
    unsigned long fbcap;
} tabst[4];

static const int tab_sms[4] = {120, 89, 103, 86};

int ss_tab(int sm)
{
    int ti = sm == 80 || sm == 86 || sm == 87 || sm == 89 ? 3 : sm >= 100 && sm < 110 ? 2 : 0;
    int wi = ss_tab_keys == ss89_tab_keys ? 1 : ss_tab_keys == ss103_tab_keys ? 2 : ss_tab_keys == ss86_tab_keys ? 3 : 0, was = tab_sms[wi];
    struct tabst *o = &tabst[wi], *n = &tabst[ti];
    static const struct ss_tkey *const keys[4] = {ss120_tab_keys, ss89_tab_keys, ss103_tab_keys, ss86_tab_keys};
    static const int *const nkeys[4] = {&ss120_tab_nkeys, &ss89_tab_nkeys, &ss103_tab_nkeys, &ss86_tab_nkeys};
    static const struct ss_pair *const pairs[4] = {ss120_tab_pairs, ss89_tab_pairs, ss103_tab_pairs, ss86_tab_pairs};
    static const long *const npairs[4] = {&ss120_tab_npairs, &ss89_tab_npairs, &ss103_tab_npairs, &ss86_tab_npairs};
    static const int *const anti[4] = {&ss120_tab_anti, &ss89_tab_anti, &ss103_tab_anti, &ss86_tab_anti};
    if (ti == 0 && (sm < 120 || sm >= 130)) return was;
    if (ss_tab_nkeys >= 0 && ss_tab_keys == keys[ti]) return was;
    o->th = th, o->thcap = thcap, o->tg = tg, o->ntg = ntg, o->tb = tb, o->ntb = ntb, o->kmax = kmax, o->kamax = kamax;
    o->kmma = kmma, o->tm = tm, o->ntm = ntm, o->kg1 = kg1, o->kg2 = kg2, o->fbt = fbt, o->fbcap = fbcap;
    th = n->th, thcap = n->thcap, tg = n->tg, ntg = n->ntg, tb = n->tb, ntb = n->ntb, kmax = n->kmax, kamax = n->kamax;
    kmma = n->kmma, tm = n->tm, ntm = n->ntm, kg1 = n->kg1, kg2 = n->kg2, fbt = n->fbt, fbcap = n->fbcap;
    ss_tab_keys = keys[ti];
    ss_tab_nkeys = *nkeys[ti];
    ss_tab_pairs = pairs[ti];
    ss_tab_npairs = *npairs[ti];
    ss_tab_anti = *anti[ti];
    return was;
}

/* the hazard checker is a part of the scheduler: every build of sched.c has it */
#include "hazard.c"

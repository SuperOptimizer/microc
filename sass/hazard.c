/* hazard.c - the static check of a scheduled function: does every reader get what its producer wrote?
 *
 * Over the control flow (flow.c's edges, BSYNC's included), from the function's entry with nothing on its way, each
 * register (R, UR, P, UP: sched.c's slots) carries what may still be coming to it:
 *   - from an instruction whose result comes when it comes (a load, MUFU, S2R, SHFL, ATOM...: its mnemonic, or a
 *     key ptxas gives a write barrier, the table's bar & 1): the barriers that stand for it, or "none" if it holds
 *     none. Waiting for a barrier (the wait mask; DEPBAR, every one) clears it. A reader or a second writer of the
 *     register while one is left is a violation ("var": the result may not be there, or may land on the new one).
 *   - from a counted instruction (fixed latency): the cycles of stall counts since it issued, the fewest over the
 *     paths. A reader sooner than the table's gap for the pair (ptxas's smallest: ss_gap_seen) is a violation
 *     ("fix"). A pair the table does not have is not checked (counted: "unchecked").
 * An instruction with stall 0 in the yield form drains: nothing issues behind it until it is done, so its own result
 * is there for the next one. An instruction without a class (carried raw) is taken to drain everything.
 *
 * SASS_HAZARD=1 (sched.c, after each function it schedules) logs what this finds on stderr; =fail aborts on any.
 * pxtool hazard CUBIN...: the same over the code sections of cubins (ptxas's included: they must have none).
 * What it does not see: write-after-read (a store or load reading an operand late, rbar), and memory. */
#include "sched.h"
#include "roles.h"
#include "sass.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HZ_NS 1024 /* kind * 256 + number, as sched.c's slots */
#define HZ_NONE 255
#define HZ_NOBAR 64
#define HZ_NQ 3

/* Queues whose results come in the order they were issued: what waits for one has all those of its queue before it
   (ptxas leaves the earlier ones without a barrier: qcf1c's attention, an LDSM read 35 instructions later, behind a wait
   for a later LDSM's barrier). 1: loads from shared memory (LDS, LDSM, as sched.c's shmem_ld); 2: MUFU. */
static int hz_queue(const struct sass_insn *in)
{
    const char *n = sass_classes[in->cls].name;
    if (!strncmp(n, "LDS", 3) && strncmp(n, "LDSTS", 5)) return 1;
    if (!strncmp(n, "MUFU", 4)) return 2;
    return 0;
}

struct hzst {
    unsigned char sb[HZ_NS]; /* barriers the var result waits on; HZ_NOBAR: it holds none */
    unsigned char el[HZ_NS]; /* cycles since the counted producer issued, HZ_NONE: nothing on its way */
    int pv[HZ_NS];           /* the var producer (for the log) */
    int pf[HZ_NS];           /* the counted producer */
    unsigned char q[HZ_NS];  /* the var producer's in-order queue (hz_queue), 0 none */
    unsigned char cv[HZ_NS]; /* barriers set by later producers of its queue: waiting for one is waiting for it too */
};

static int hz_slot(const struct sass_reg *r, int k) { return r->kind * 256 + ((r->n + k) & 255); }

static int hz_var(const struct sass_insn *in, const struct ss_gi *g)
{
    static const char *const v[] = {"LD", "ATOM", "MUFU", "S2R", "S2UR", "SHFL", "REDUX", "MATCH", "SULD", "SUATOM", "TEX",
                                    "TLD", "TXQ", "TMML", "QSPC", 0};
    const char *n = sass_classes[in->cls].name;
    int i;
    for (i = 0; v[i]; i++)
        if (!strncmp(n, v[i], strlen(v[i]))) return 1;
    return g->key >= 0 && (ss_tab_keys[g->key].bar & 1);
}

static int hz_cls(const struct sass_insn *in, const char *pre) { return in->cls >= 0 && !strncmp(sass_classes[in->cls].name, pre, strlen(pre)); }

static int hz_breg(const struct sass_insn *in)
{
    const struct sass_class *k = &sass_classes[in->cls];
    int i;
    for (i = 0; i < k->nf; i++)
        if (k->f[i].kind == SASS_K_BREG) return (int)in->f[i];
    return -1;
}

/* BSYNC Bn's edges: to the target of each BSSY Bn whose setting reaches it (the forward edges from the BSSY on, not
   through another BSSY Bn). flow.c takes the BSSY Bn before it in the code whose target is after it, which is not the
   one that set Bn where the code of two regions interleaves (an own-SASS kernel: BSYNC B2 at 0x1110 of a region begun
   at 0x08e0, inside 0x1040's in address only): an edge no thread takes, and a result on its way there it never has. */
static int hz_bsync_edges(const struct sp_func *f, const struct sf_flow *w, int **out)
{
    int n = f->n, i, k, *pos, *stk, ns, ne = 0, cap = 64, *e = (int *)malloc(64 * 2 * sizeof(int));
    unsigned char *seen = (unsigned char *)malloc((size_t)n + 1);
    pos = (int *)malloc(((size_t)f->nextid + 1) * sizeof(int));
    stk = (int *)malloc(((size_t)n + 1) * sizeof(int));
    for (i = 0; i <= f->nextid; i++) pos[i] = -1;
    for (i = 0; i < n; i++)
        if (f->v[i].id >= 0 && f->v[i].id <= f->nextid) pos[f->v[i].id] = i;
    for (k = 0; k < n; k++) {
        int b, t;
        if (!hz_cls(&f->v[k].in, "BSSY_") || f->v[k].tgt < 0 || (t = pos[f->v[k].tgt]) < 0) continue;
        b = hz_breg(&f->v[k].in);
        memset(seen, 0, (size_t)n + 1);
        ns = 0;
        if (k + 1 < n) stk[ns++] = k + 1, seen[k + 1] = 1;
        while (ns) {
            int j = stk[--ns], q;
            if (hz_cls(&f->v[j].in, "BSSY_") && hz_breg(&f->v[j].in) == b) continue;
            if (hz_cls(&f->v[j].in, "BSYNC_") && hz_breg(&f->v[j].in) == b) {
                if (t != j + 1 || w->succ[2 * j] < 0) {
                    if (ne == cap) cap *= 2, e = (int *)realloc(e, (size_t)cap * 2 * sizeof(int));
                    e[2 * ne] = j, e[2 * ne + 1] = t, ne++;
                }
            }
            for (q = 0; q < 2; q++) {
                int x = w->succ[2 * j + q];
                if (x >= 0 && !seen[x]) seen[x] = 1, stk[ns++] = x;
            }
        }
    }
    free(seen);
    free(pos);
    free(stk);
    *out = e;
    return ne;
}

static int hz_merge(struct hzst *d, const struct hzst *s)
{
    int i, ch = 0;
    for (i = 0; i < HZ_NS; i++) {
        if ((d->sb[i] | s->sb[i]) != d->sb[i]) d->sb[i] |= s->sb[i], d->pv[i] = s->pv[i], ch = 1;
        if (s->el[i] < d->el[i]) d->el[i] = s->el[i], d->pf[i] = s->pf[i], ch = 1;
        if (s->q[i] != d->q[i] && s->sb[i]) d->q[i] = 0, d->cv[i] = 0; /* (different producers: no cover) */
        if ((d->cv[i] & s->cv[i]) != d->cv[i]) d->cv[i] &= s->cv[i], ch = 1;
    }
    return ch;
}

static void hz_regname(int s, char *b)
{
    static const char *const k[] = {"R", "UR", "P", "UP"};
    sprintf(b, "%s%d", k[s >> 8], s & 255);
}

struct hzctx {
    const struct sp_func *f;
    const struct sf_flow *w;
    struct ss_gi *gi;
    unsigned char *var;
    FILE *log;
    const char *name;
    long nviol, nunch, nfix, nvar;
};

static void hz_report(struct hzctx *c, int i, int p, int s, const char *what)
{
    char t1[256], t2[256], rn[16];
    c->nviol++;
    if (!c->log) return;
    sass_print(&c->f->v[i].in, (sass_u64)i * 16, t1);
    if (p >= 0) sass_print(&c->f->v[p].in, (sass_u64)p * 16, t2);
    else strcpy(t2, "?");
    hz_regname(s, rn);
    fprintf(c->log, "hazard %s %04x %s | %s %s from %04x %s\n", c->name ? c->name : "-", i * 16, t1, what, rn, p >= 0 ? p * 16 : 0, t2);
}

/* one instruction: check (if rep), then its effect on st */
static void hz_step(struct hzctx *c, struct hzst *st, int i, int rep)
{
    const struct sass_insn *in = &c->f->v[i].in;
    const struct sass_ru *ru = &c->w->ru[i];
    int u, k, s, adv;
    char what[64];
    if (in->cls < 0) {
        memset(st->sb, 0, sizeof st->sb);
        memset(st->el, HZ_NONE, sizeof st->el);
        return;
    }
    if (in->wait) {
        for (s = 0; s < HZ_NS; s++)
            if ((st->sb[s] & in->wait) || (st->q[s] && (st->cv[s] & in->wait))) st->sb[s] = 0, st->cv[s] = 0;
        /* (a wait lets time pass that is not counted: the table's gaps are for pairs with none between) */
        memset(st->el, HZ_NONE, sizeof st->el);
    }
    if (!strncmp(sass_classes[in->cls].name, "DEPBAR", 6))
        for (s = 0; s < HZ_NS; s++) st->sb[s] &= HZ_NOBAR;
    for (u = 0; u < ru->nu; u++)
        for (k = 0; k < ru->use[u].w; k++) {
            s = hz_slot(&ru->use[u], k);
            if (st->sb[s]) {
                if (rep) {
                    if (st->sb[s] & HZ_NOBAR) strcpy(what, "var-read (producer holds no barrier)");
                    else sprintf(what, "var-read (barriers 0x%x not waited)", st->sb[s]);
                    hz_report(c, i, st->pv[s], s, what);
                    c->nvar++;
                }
                st->sb[s] = 0; /* (once) */
            }
            if (st->el[s] != HZ_NONE && st->pf[s] >= 0) {
                int g = ss_gap_seen(&c->gi[st->pf[s]], &c->gi[i]);
                /* (the scheduler's rule, not ptxas's: the table's gap, at most GAP_ANY for what is not a product -
                   ptxas itself goes under the table where its corpus never did: qcf1c's ISETP -> @!P LEA at 14, table 18) */
                if (g > 15 && !c->gi[st->pf[s]].mma) g = 15;
                if (g < 0 && rep) c->nunch++;
                if (g > 0 && st->el[s] < g && rep) {
                    sprintf(what, "fix-read %d cycles, table %d", st->el[s], g);
                    hz_report(c, i, st->pf[s], s, what);
                    c->nfix++;
                }
            }
        }
    for (u = 0; u < ru->nd; u++)
        for (k = 0; k < ru->def[u].w; k++) {
            s = hz_slot(&ru->def[u], k);
            if (st->sb[s] && rep) {
                sprintf(what, "var-write (barriers 0x%x not waited)", st->sb[s] & 63);
                hz_report(c, i, st->pv[s], s, what);
                c->nvar++;
            }
            if (c->var[i]) {
                /* (the predicate an ATOM says whether it could add in comes with its read barrier: ptxas has the branch
                   on it wait for that, as sched.c does) */
                unsigned char b = in->wbar < 6                                                           ? (unsigned char)(1u << in->wbar)
                                  : in->rbar < 6 && (ru->def[u].kind == SASS_RK_P || ru->def[u].kind == SASS_RK_UP) ? (unsigned char)(1u << in->rbar)
                                                                                                          : HZ_NOBAR;
                st->q[s] = (ru->flags & SASS_RU_COND) && st->sb[s] ? 0 : (unsigned char)hz_queue(in);
                st->cv[s] = 0;
                st->sb[s] = (ru->flags & SASS_RU_COND) ? (unsigned char)(st->sb[s] | b) : b;
                st->pv[s] = i;
                if (!(ru->flags & SASS_RU_COND)) st->el[s] = HZ_NONE;
            } else {
                if (!(ru->flags & SASS_RU_COND)) st->sb[s] = 0;
                st->el[s] = 0;
                st->pf[s] = i;
            }
        }
    if (c->var[i] && hz_queue(in) && in->wbar < 6) {
        /* what of its queue is on its way before it is done when it is */
        int qq = hz_queue(in);
        for (s = 0; s < HZ_NS; s++)
            if (st->sb[s] && st->q[s] == qq && st->pv[s] != i) st->cv[s] |= (unsigned char)(1u << in->wbar);
    }
    if (in->stall == 0 && !in->noyield) {
        /* it drains: its own result is there */
        for (u = 0; u < ru->nd; u++)
            for (k = 0; k < ru->def[u].w; k++) {
                s = hz_slot(&ru->def[u], k);
                if (st->pv[s] == i) st->sb[s] = 0;
            }
        memset(st->el, HZ_NONE, sizeof st->el); /* (nothing issues until it is done: time not counted) */
        adv = 1;
    } else
        adv = in->stall ? (int)in->stall : 1;
    for (s = 0; s < HZ_NS; s++)
        if (st->el[s] != HZ_NONE) st->el[s] = st->el[s] + adv >= 200 ? HZ_NONE : (unsigned char)(st->el[s] + adv);
}

int ss_hazard(const struct sp_func *f, FILE *log, const char *name)
{
    struct sf_flow w;
    struct hzctx c;
    struct hzst **at, cur;
    unsigned char *lead, *inq;
    int *q, nq = 0, n = f->n, i, j, pass, nbs, *bs;
    if (n <= 0) return 0;
    if (sf_build(&w, f)) return 0;
    memset(&c, 0, sizeof c);
    c.f = f;
    c.w = &w;
    c.log = log;
    c.name = name;
    c.gi = (struct ss_gi *)calloc((size_t)n, sizeof *c.gi);
    c.var = (unsigned char *)calloc((size_t)n, 1);
    for (i = 0; i < n; i++) {
        ss_gap_prep(&f->v[i].in, &c.gi[i]);
        c.var[i] = f->v[i].in.cls >= 0 && hz_var(&f->v[i].in, &c.gi[i]);
    }
    nbs = hz_bsync_edges(f, &w, &bs);
    lead = (unsigned char *)calloc((size_t)n + 1, 1);
    lead[0] = 1;
    for (i = 0; i < n; i++) {
        int a = w.succ[2 * i], b = w.succ[2 * i + 1];
        if (b >= 0) lead[b] = 1;
        if (b >= 0 || a != i + 1) lead[i + 1] = 1;
    }
    for (i = 0; i < nbs; i++) {
        lead[bs[2 * i + 1]] = 1;
        lead[bs[2 * i] + 1] = 1;
    }
    at = (struct hzst **)calloc((size_t)n + 1, sizeof *at);
    q = (int *)malloc(((size_t)n + 1) * sizeof *q);
    inq = (unsigned char *)calloc((size_t)n + 1, 1);
    at[0] = (struct hzst *)malloc(sizeof **at);
    memset(at[0]->sb, 0, sizeof at[0]->sb);
    memset(at[0]->el, HZ_NONE, sizeof at[0]->el);
    for (i = 0; i < HZ_NS; i++) at[0]->pv[i] = at[0]->pf[i] = -1, at[0]->q[i] = 0, at[0]->cv[i] = 0;
    for (pass = 0; pass < 2; pass++) {
        /* 0: to the fixpoint; 1: each reached block once more, saying what it finds */
        nq = 0;
        if (pass == 0) q[nq++] = 0, inq[0] = 1;
        else
            for (i = 0; i < n; i++)
                if (at[i]) q[nq++] = i;
        while (nq) {
            int b = pass ? q[--nq] : q[--nq], last;
            if (!pass) inq[b] = 0;
            cur = *at[b];
            for (j = b;; j++) {
                hz_step(&c, &cur, j, pass);
                if (j + 1 >= n || lead[j + 1]) break;
            }
            last = j;
            if (pass) continue;
            {
                int sx[2 + 64], ns = 0, k2;
                if (w.succ[2 * last] >= 0) sx[ns++] = w.succ[2 * last];
                if (w.succ[2 * last + 1] >= 0) sx[ns++] = w.succ[2 * last + 1];
                for (k2 = 0; k2 < nbs && ns < 66; k2++)
                    if (bs[2 * k2] == last) sx[ns++] = bs[2 * k2 + 1];
                for (k2 = 0; k2 < ns; k2++) {
                    int t = sx[k2], ch;
                    if (!at[t]) {
                        at[t] = (struct hzst *)malloc(sizeof **at);
                        *at[t] = cur;
                        ch = 1;
                    } else
                        ch = hz_merge(at[t], &cur);
                    if (ch && !inq[t]) q[nq++] = t, inq[t] = 1;
                }
            }
        }
    }
    if (log && getenv("SASS_HAZARD_STAT"))
        fprintf(log, "hazard-stat %s insns %d violations %ld (var %ld fix %ld) unchecked-pairs %ld\n", name ? name : "-", n, c.nviol, c.nvar, c.nfix, c.nunch);
    for (i = 0; i <= n; i++) free(at[i]);
    free(at);
    free(q);
    free(inq);
    free(lead);
    free(bs);
    free(c.gi);
    free(c.var);
    sf_free(&w);
    return (int)c.nviol;
}

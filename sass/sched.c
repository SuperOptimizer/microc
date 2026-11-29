/* sched.c - the scheduling fields of a function, set by rule (docs/sass-sm120.md, section 4c).
 *
 * What is known to be right on the device: an instruction with stall 0 and the yield form ("drain") lets
 * nothing issue behind it until everything in flight has completed, so a function of only such instructions
 * needs no analysis; ptxas -O0 writes exactly that.  It costs time: straight-line arithmetic runs one
 * instruction per round trip of the pipeline.
 *
 * ss_schedule keeps the drain on every instruction that is not plain arithmetic (loads, stores, control,
 * anything that takes a barrier anywhere in ptxas's output) and gives the others stall counts, so that a
 * value's reader issues no sooner after its producer than ptxas has ever let that pair of instruction
 * classes follow each other without a barrier wait in between (schedtab.c, collected by ss_collect from
 * ptxas's cubins).  A pair ptxas never showed drains.  Barriers and reuse flags are never set.
 *
 * The gap between a producer and a reader is the sum of the stall counts from the producer up to the
 * instruction before the reader (section 4, measured). */
#include "sched.h"
#include "roles.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NSLOT 1024 /* kind * 256 + number */
#define NPEND 3    /* producers of one register that may still be in flight */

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

/* the kind of use: SS_T_G the guard, else by the register's kind */
static int use_type(const struct sass_insn *in, const struct sass_reg *r, int first)
{
    if (first && in->pg != 7 && (r->kind == SASS_RK_P || r->kind == SASS_RK_UP) && r->n == in->pg &&
        !(sass_classes[in->cls].flags & SASS_CF_OWNGUARD))
        return SS_T_G;
    return r->kind;
}

/* ---- what ptxas does ---- */

void ss_stat_init(struct ss_stat *s)
{
    size_t n = (size_t)sass_nclasses;
    memset(s, 0, sizeof *s);
    s->min = (unsigned char *)calloc(n * n * SS_NT, 1);
    s->cnt = (unsigned *)calloc(n * n * SS_NT, sizeof *s->cnt);
    s->n = (long *)calloc(n, sizeof(long));
    s->nbar = (long *)calloc(n, sizeof(long));
    s->ndef = (long *)calloc(n, sizeof(long));
}

void ss_stat_free(struct ss_stat *s)
{
    free(s->min);
    free(s->cnt);
    free(s->n);
    free(s->nbar);
    free(s->ndef);
}

static void rec(struct ss_stat *s, int p, int c, int type, long gap)
{
    size_t k = ((size_t)p * (size_t)sass_nclasses + (size_t)c) * SS_NT + (size_t)type;
    if (gap > 250) gap = 250;
    if (gap < 0) return;
    if (!s->cnt[k] || gap < s->min[k]) s->min[k] = (unsigned char)gap;
    s->cnt[k]++;
}

void ss_collect(const struct sp_func *f, struct ss_stat *s)
{
    int *prod = (int *)malloc(NSLOT * sizeof(int));
    int *rdr = (int *)malloc(NSLOT * NPEND * sizeof(int)); /* the last readers of each register */
    long *tp = (long *)malloc(NSLOT * sizeof(long)), t = 0;
    long *tin = (long *)malloc(((size_t)f->n + 1) * sizeof(long)); /* when each instruction issued */
    char *label = (char *)calloc((size_t)f->n + 1, 1);
    int i, j, k, u, reset = 1;
    for (i = 0; i < f->n; i++) {
        if (f->v[i].tgt >= 0 && f->v[i].tgt < f->n) label[f->v[i].tgt] = 1;
        if (f->v[i].in.cls >= 0 && (!strncmp(sass_classes[f->v[i].in.cls].name, "BRX", 3) || !strncmp(sass_classes[f->v[i].in.cls].name, "JMX", 3))) {
            /* targets in a table: not followed here */
            free(prod); free(tp); free(label); free(rdr); free(tin);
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
        if (in->cls < 0) {
            reset = 1;
            continue;
        }
        sass_roles(in, &ru);
        ctl = is_control(in, &ru);
        s->n[in->cls]++;
        if (in->wbar != 7 || in->rbar != 7) s->nbar[in->cls]++;
        if (ru.nd) s->ndef[in->cls]++;
        if (in->wait) {
            /* it waits for a barrier: the time that passes is not in the stall counts */
            for (i = 0; i < NSLOT; i++) prod[i] = -1;
            for (i = 0; i < NSLOT * NPEND; i++) rdr[i] = -1;
        } else if (!(ru.flags & SASS_RU_UNSURE)) {
            for (u = 0; u < ru.nu; u++)
                for (k = 0; k < ru.use[u].w; k++) {
                    int sl = slot_of(&ru.use[u], k);
                    if (prod[sl] >= 0) rec(s, f->v[prod[sl]].in.cls, in->cls, use_type(in, &ru.use[u], u == 0), t - tp[sl]);
                }
            for (u = 0; u < ru.nd; u++)
                for (k = 0; k < ru.def[u].w; k++) {
                    int sl = slot_of(&ru.def[u], k);
                    if (prod[sl] >= 0) rec(s, f->v[prod[sl]].in.cls, in->cls, SS_T_W, t - tp[sl]);
                    for (i = 0; i < NPEND; i++)
                        if (rdr[sl * NPEND + i] >= 0) rec(s, f->v[rdr[sl * NPEND + i]].in.cls, in->cls, SS_T_A, t - tin[rdr[sl * NPEND + i]]);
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
                        tp[sl] = t;
                    }
                }
            for (u = 0; u < ru.nu; u++)
                for (k = 0; k < ru.use[u].w; k++) {
                    int sl = slot_of(&ru.use[u], k);
                    if (rdr[sl * NPEND] == j) continue;
                    for (i = NPEND - 1; i > 0; i--) rdr[sl * NPEND + i] = rdr[sl * NPEND + i - 1];
                    rdr[sl * NPEND] = j;
                }
        }
        t += in->stall;
    }
    free(prod);
    free(tp);
    free(label);
    free(rdr);
    free(tin);
}

/* ---- the table ---- */

static int *cls_of;   /* schedtab's class numbers in sass_classes, -1: gone */
static char *pure;    /* by class */
static unsigned char *full; /* by class: the largest of its gaps to any reader, after which its result is taken to be there */
static int ready;

static void tab_init(void)
{
    int i, j;
    if (ready) return;
    cls_of = (int *)malloc((size_t)(ss_tab_nnames + 1) * sizeof(int));
    pure = (char *)calloc((size_t)sass_nclasses + 1, 1);
    for (i = 0; i < ss_tab_nnames; i++) {
        cls_of[i] = -1;
        for (j = 0; j < sass_nclasses; j++)
            if (!strcmp(sass_classes[j].name, ss_tab_names[i])) {
                cls_of[i] = j;
                pure[j] = ss_tab_pure[i];
                break;
            }
    }
    full = (unsigned char *)calloc((size_t)sass_nclasses + 1, 1);
    {
        long q;
        for (q = 0; q < ss_tab_npairs; q++) {
            int c = cls_of[ss_tab_pairs[q].p];
            if (c >= 0 && ss_tab_pairs[q].gap > full[c]) full[c] = ss_tab_pairs[q].gap;
        }
        /* a class never seen as a producer, or with a gap no single stall count gives: it drains */
        for (j = 0; j < sass_nclasses; j++)
            if (full[j] == 0 || full[j] > 15) pure[j] = 0;
    }
    ready = 1;
}

/* the smallest gap ptxas left between producer class p and a use of kind type in class c; -1: never seen */
static int gap_of(int p, int c, int type)
{
    long lo = 0, hi = ss_tab_npairs - 1;
    while (lo <= hi) {
        long mid = (lo + hi) / 2;
        const struct ss_pair *q = &ss_tab_pairs[mid];
        int qp = cls_of[q->p], qc = cls_of[q->c];
        /* (the table is sorted by its own numbers, which follow sass_classes' order when both are current) */
        if (qp < 0 || qc < 0) return -1;
        if (qp != p) {
            if (qp < p) lo = mid + 1; else hi = mid - 1;
        } else if (qc != c) {
            if (qc < c) lo = mid + 1; else hi = mid - 1;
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
    int ins[NPEND]; /* producers */
    long t[NPEND];
    int n;
    int rins[NPEND]; /* readers */
    long rt[NPEND];
    int rn, rmany;
};

static void set_drain(struct sass_insn *in)
{
    in->stall = 0;
    in->noyield = 0;
}

int ss_schedule(struct sp_func *f, long *nstalled)
{
    struct pend *pd;
    char *label;
    int *pos;
    long t = 0, ns = 0, tmax = 0, rlo = 0, rhi = 0x7fffffff;
    int i, j, k, u, live = 0 /* something may be in flight */, brx = 0;

    tab_init();
    {
        /* SASS_SCHED_RANGE=lo:hi: only instructions lo .. hi-1 of each function may get stall counts (to find one) */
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
        set_drain(in);
        if (!strncmp(sass_classes[in->cls].name, "BRX", 3) || !strncmp(sass_classes[in->cls].name, "JMX", 3)) brx = 1;
    }
    if (brx) return 0; /* targets in a table: everything drains */

    pd = (struct pend *)calloc(NSLOT, sizeof *pd);
    label = (char *)calloc((size_t)f->n + 1, 1);
    pos = (int *)malloc((size_t)(f->nextid + 1) * sizeof(int));
    for (i = 0; i < f->nextid; i++) pos[i] = -1;
    for (i = 0; i < f->n; i++) pos[f->v[i].id] = i;
    for (i = 0; i < f->n; i++)
        if (f->v[i].tgt >= 0 && f->v[i].tgt < f->nextid && pos[f->v[i].tgt] >= 0) label[pos[f->v[i].tgt]] = 1;

    for (j = 0; j < f->n; j++) {
        struct sass_insn *in = &f->v[j].in;
        struct sass_ru ru;
        int isp, force = 0, toomany = 0;
        long need = 0;
        if (in->cls < 0) {
            /* carried as it is: what stood before it must be over */
            if (live) {
                if (tmax > t) f->v[j - 1].in.stall += (unsigned)(tmax - t);
                if (f->v[j - 1].in.stall > 15) f->v[j - 1].in.stall = 15;
                memset(pd, 0, NSLOT * sizeof *pd);
            }
            live = 0;
            continue;
        }
        sass_roles(in, &ru);
        isp = pure[in->cls] && !is_control(in, &ru);
        if (j < rlo || j >= rhi) isp = 0;
        if (label[j]) force = 1;
        if (live && !force) {
            for (u = 0; u < ru.nu && !force; u++)
                for (k = 0; k < ru.use[u].w && !force; k++) {
                    const struct pend *q = &pd[slot_of(&ru.use[u], k)];
                    int ty = use_type(in, &ru.use[u], u == 0);
                    for (i = 0; i < q->n; i++) {
                        int g = gap_of(f->v[q->ins[i]].in.cls, in->cls, ty);
                        if (g < 0) force = 1;
                        else if (q->t[i] + g - t > need) need = q->t[i] + g - t;
                    }
                }
            for (u = 0; u < ru.nd && !force; u++)
                for (k = 0; k < ru.def[u].w && !force; k++) {
                    const struct pend *q = &pd[slot_of(&ru.def[u], k)];
                    for (i = 0; i < q->n; i++) {
                        int g = gap_of(f->v[q->ins[i]].in.cls, in->cls, SS_T_W);
                        if (g < 0) force = 1;
                        else if (q->t[i] + g - t > need) need = q->t[i] + g - t;
                    }
                    /* those that read the register must have done so */
                    if (q->rmany) force = 1;
                    for (i = 0; i < q->rn; i++) {
                        int g = gap_of(f->v[q->rins[i]].in.cls, in->cls, SS_T_A);
                        if (g < 0) force = 1;
                        else if (q->rt[i] + g - t > need) need = q->rt[i] + g - t;
                    }
                }
            if (!force && need > 0) {
                /* live: the instruction before is one with a stall count */
                struct sass_insn *b = &f->v[j - 1].in;
                if (b->stall + need > 15) {
                    force = 1;
                } else {
                    b->stall += (unsigned)need;
                    t += need;
                }
            }
        }
        if (live && (force || !isp)) {
            /* the run of counted instructions ends here: every result of it is waited for in full (what
               a drain waits for beyond the instruction that has it is not relied on) */
            struct sass_insn *b = &f->v[j - 1].in;
            if (tmax > t) {
                b->stall += (unsigned)(tmax - t); /* at most the largest full latency: 15 */
                if (b->stall > 15) b->stall = 15;
            }
            memset(pd, 0, NSLOT * sizeof *pd);
            live = 0;
        }
        if (!isp) continue;
        in->stall = 1;
        ns++;
        if (t + full[in->cls] > tmax || !live) tmax = t + full[in->cls];
        for (u = 0; u < ru.nd; u++)
            for (k = 0; k < ru.def[u].w; k++) {
                struct pend *q = &pd[slot_of(&ru.def[u], k)];
                if (!(ru.flags & (SASS_RU_COND | SASS_RU_MAYDEF))) q->n = 0;
                if (q->n == NPEND) {
                    /* too many to follow: wait for all of them here */
                    in->stall = 15;
                    q->n = 0;
                    toomany = 1;
                }
                if (q->n < NPEND) {
                    q->ins[q->n] = j;
                    q->t[q->n] = t;
                    q->n++;
                }
            }
        for (u = 0; u < ru.nu; u++)
            for (k = 0; k < ru.use[u].w; k++) {
                struct pend *q = &pd[slot_of(&ru.use[u], k)];
                if (q->rn && q->rins[q->rn - 1] == j) continue;
                if (q->rn == NPEND) {
                    q->rmany = 1;
                } else {
                    q->rins[q->rn] = j;
                    q->rt[q->rn] = t;
                    q->rn++;
                }
            }
        live = 1;
        t += in->stall;
        if (toomany) {
            /* 15 covers every full latency before it; its own result is followed as usual */
            for (i = 0; i < NSLOT; i++) {
                if (pd[i].n && pd[i].ins[pd[i].n - 1] != j) pd[i].n = 0;
                if (!(pd[i].rn && pd[i].rins[pd[i].rn - 1] == j)) pd[i].rn = 0;
                pd[i].rmany = 0;
            }
            tmax = t - in->stall + full[in->cls];
        }
    }
    /* the form of the yield bit ptxas uses: set for stall counts 1 to 11 */
    for (j = 0; j < f->n; j++) {
        struct sass_insn *in = &f->v[j].in;
        if (in->cls >= 0) in->noyield = in->stall >= 1 && in->stall <= 11;
    }
    if (nstalled) *nstalled += ns;
    free(pd);
    free(label);
    free(pos);
    return 0;
}

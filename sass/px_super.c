/* px_super.c - a superoptimiser over our own SASS for one kernel (docs/sass-superopt.md).
 *
 * STOKE's idea on px's output, with the device's time as the last word:
 *
 *   1. switches: the kernel is compiled under each of a list of px's switches (software pipelining: how many
 *      loads the list scheduler looks ahead, the latency it plans for, the register margin, unrolling, load
 *      hoisting, the order kept) and each different code is timed; the switches that helped are tried together;
 *   2. order: from the fastest, simulated annealing moves instructions within their basic blocks, a move
 *      being legal only where it crosses nothing it depends on (registers by sass_roles, memory by space,
 *      and nothing crosses control flow, barriers, fences or an instruction not understood). The cost is
 *      static: sched.c's control bits for the block (the stalls it must have) and a one-warp simulation of
 *      the loads' latencies, against the pipes' bound for the warps that share a scheduler, weighted by the
 *      loop depth. Each chain's best is a candidate;
 *   3. control bits: each candidate also with operand reuse flags on consecutive matrix products that read
 *      the same fragment, and with the yield bit cleared;
 *   4. every candidate is timed by the caller on the kernel's own arguments and checked against the
 *      baseline's results; the fastest correct one is kept.
 *
 * The control bits are always sched.c's for the order (correct by construction as far as its tables are):
 * nothing here lowers a stall, drops a barrier or a wait. Reuse flags are the one thing set that sched.c does
 * not: their candidates stand or fall by the check of results. */
#define _XOPEN_SOURCE 600 /* (clock_gettime, snprintf) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "px.h"
#include "px_isel.h"
#include "px_cc.h"
#include "px_elf.h"
#include "sched.h"
#include "roles.h"
#include "sass.h"
#include "px_super.h"

static double sx_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + 1e-9 * (double)t.tv_nsec;
}

static unsigned long sx_rng;
static unsigned sx_rand(void)
{
    sx_rng ^= sx_rng << 13;
    sx_rng ^= sx_rng >> 7;
    sx_rng ^= sx_rng << 17;
    return (unsigned)(sx_rng >> 11);
}
static double sx_unif(void) { return (double)(sx_rand() & 0xffffff) / (double)0x1000000; }

/* e^-x for x >= 0 (no libm in every build of the run time) */
static double sx_expm(double x)
{
    double r = 1, t = 1;
    int k, n = 0;
    if (x > 30)
        return 0;
    while (x > 0.5)
        x *= 0.5, n++;
    for (k = 1; k < 12; k++)
        t *= x / k, r += (k & 1) ? -t : t;
    while (n--)
        r *= r;
    return r;
}

/* ---- what each instruction is ---- */

#define SF_FENCE 1   /* nothing moves across it, and it does not move */
#define SF_LOAD 2
#define SF_STORE 4
#define SF_G 8       /* global (and generic) memory */
#define SF_S 16      /* shared */
#define SF_L 32      /* local */
#define SF_MMA 64
#define SF_VAR 128   /* its result comes after a time no stall count covers (a scoreboard barrier) */

struct sx_in {
    unsigned fl;
    int lat;  /* SF_VAR: the latency the cost model plans for */
    struct sass_ru ru;
};

/* mnemonics that may move (the rest are fences): arithmetic, conversions, moves, the matrix products, shared,
   global and local loads and stores, atomics and reductions by space */
static const char *const sx_mov[] = {
    "IADD3", "IADD", "IMAD", "IMNMX", "VIMNMX", "VIMNMX3", "ISETP", "LEA", "LOP3", "SHF", "SHL", "SHR", "MOV", "PRMT", "SEL",
    "FSEL", "FADD", "FMUL", "FFMA", "FMNMX", "FMNMX3", "FSETP", "FSET", "FADD2", "FMUL2", "FFMA2", "MUFU", "F2F", "F2I", "I2F",
    "I2FP", "F2FP", "F2IP", "FRND", "HADD2", "HMUL2", "HFMA2", "HSETP2", "HMNMX2", "HSET2", "IABS", "POPC", "FLO", "BREV", "BMSK",
    "PLOP3", "P2R", "R2P", "VOTE", "VOTEU", "HMMA", "IMMA", "OMMA", "QMMA", "LDSM", "STSM", "LDS", "STS", "LDG", "STG", "LDL", "STL",
    "LDC", "LDCU", "ULDC", "SHFL", "S2R", "S2UR", "CS2R", "R2UR", "UIADD3", "UMOV", "ULOP3", "USHF", "UISETP", "ULEA", "UIMAD",
    "USEL", "UPRMT", "UFLO", "UPOPC", "UBREV", "UPLOP3", "USHL", "USHR", "UIABS", "UIMNMX", "IDP", "DADD", "DMUL", "DFMA", "NOP",
    "ATOMG", "REDG", "RED", "ATOMS", "REDS", "LDGSTS", "I2I", "IMUL", "FCHK", "REDUX", "MATCH", 0};

static int sx_base(const char *t, char *b)
{
    int n = 0;
    if (t[0] == '@') {
        while (*t && *t != ' ')
            t++;
        while (*t == ' ')
            t++;
    }
    while (t[n] && t[n] != '.' && t[n] != ' ' && n < 15)
        b[n] = t[n], n++;
    b[n] = 0;
    return n;
}

static void sx_classify(const struct sass_insn *in, int tgt, struct sx_in *x, int latg)
{
    char t[256], b[16];
    int k, ok = 0;
    memset(x, 0, sizeof *x);
    if (in->cls < 0 || tgt >= 0 || in->wbar != 7 || in->rbar != 7 || in->wait) {
        x->fl = SF_FENCE;
        return;
    }
    sass_print(in, 0, t);
    sx_base(t, b);
    for (k = 0; sx_mov[k]; k++)
        if (!strcmp(b, sx_mov[k]))
            ok = 1;
    if (ok && (strstr(t, "SR_CLOCK") || strstr(t, "SR_GLOBALTIMER") || strstr(t, ".STRONG") || strstr(t, ".SYS") ||
               strstr(t, ".VOLATILE") || strstr(t, ".MMIO")))
        ok = 0;
    sass_roles(in, &x->ru);
    if (!ok || (x->ru.flags & (SASS_RU_UNSURE | SASS_RU_CALL | SASS_RU_RET | SASS_RU_EXIT))) {
        x->fl = SF_FENCE;
        return;
    }
    if (!strcmp(b, "LDG"))
        x->fl = SF_LOAD | SF_G | SF_VAR, x->lat = latg;
    else if (!strcmp(b, "STG"))
        x->fl = SF_STORE | SF_G;
    else if (!strcmp(b, "ATOMG") || !strcmp(b, "REDG") || !strcmp(b, "RED"))
        x->fl = SF_LOAD | SF_STORE | SF_G | SF_VAR, x->lat = latg;
    else if (!strcmp(b, "LDS") || !strcmp(b, "LDSM"))
        x->fl = SF_LOAD | SF_S | SF_VAR, x->lat = 30;
    else if (!strcmp(b, "STS") || !strcmp(b, "STSM"))
        x->fl = SF_STORE | SF_S;
    else if (!strcmp(b, "ATOMS") || !strcmp(b, "REDS"))
        x->fl = SF_LOAD | SF_STORE | SF_S | SF_VAR, x->lat = 40;
    else if (!strcmp(b, "LDGSTS"))
        x->fl = SF_LOAD | SF_STORE | SF_G | SF_S;
    else if (!strcmp(b, "LDL"))
        x->fl = SF_LOAD | SF_L | SF_VAR, x->lat = 200;
    else if (!strcmp(b, "STL"))
        x->fl = SF_STORE | SF_L;
    else if (!strcmp(b, "LDC") || !strcmp(b, "LDCU") || !strcmp(b, "ULDC"))
        x->fl = SF_VAR, x->lat = 20;
    else if (!strcmp(b, "MUFU") || !strcmp(b, "S2R") || !strcmp(b, "S2UR") || !strcmp(b, "CS2R") || !strcmp(b, "SHFL") ||
             !strcmp(b, "REDUX") || !strcmp(b, "MATCH"))
        x->fl = SF_VAR, x->lat = 24;
    else if (!strcmp(b, "F2F") || !strcmp(b, "F2I") || !strcmp(b, "I2F") || !strcmp(b, "FRND") || !strcmp(b, "I2I") ||
             !strcmp(b, "POPC") || !strcmp(b, "FLO") || !strcmp(b, "BREV") || !strcmp(b, "DADD") || !strcmp(b, "DMUL") ||
             !strcmp(b, "DFMA"))
        x->fl = SF_VAR, x->lat = 14;
    else if (!strcmp(b, "HMMA") || !strcmp(b, "IMMA") || !strcmp(b, "OMMA") || !strcmp(b, "QMMA"))
        x->fl = SF_MMA;
}

static int sx_ovl(const struct sass_reg *a, const struct sass_reg *b)
{
    return a->kind == b->kind && a->n < b->n + b->w && b->n < a->n + a->w;
}

/* b after a must stay after it */
static int sx_dep(const struct sx_in *a, const struct sx_in *b)
{
    int i, j;
    unsigned m;
    if ((a->fl | b->fl) & SF_FENCE)
        return 1;
    m = a->fl & b->fl;
    if ((a->fl & (SF_LOAD | SF_STORE)) && (b->fl & (SF_LOAD | SF_STORE)) && ((a->fl | b->fl) & SF_STORE) && (m & (SF_G | SF_S | SF_L)))
        return 1;
    for (i = 0; i < a->ru.nd; i++) {
        for (j = 0; j < b->ru.nu; j++)
            if (sx_ovl(&a->ru.def[i], &b->ru.use[j]))
                return 1;
        for (j = 0; j < b->ru.nd; j++)
            if (sx_ovl(&a->ru.def[i], &b->ru.def[j]))
                return 1;
    }
    for (i = 0; i < a->ru.nu; i++)
        for (j = 0; j < b->ru.nd; j++)
            if (sx_ovl(&a->ru.use[i], &b->ru.def[j]))
                return 1;
    return 0;
}

/* ---- the function as blocks, and the cost model ---- */

struct sx_fn {
    struct sass_insn *in;
    int *tgt;
    struct sx_in *x;
    int n;
    int *bs, nb;      /* block b is [bs[b], bs[b + 1]) */
    double *freq;     /* by loop depth */
    double *bc;       /* each block's cost as it is */
    double W;         /* warps sharing a scheduler */
    double *bp;       /* each block's bound by the pipes, for W warps */
    struct sass_insn *tmp;
};

static void sx_free(struct sx_fn *F)
{
    free(F->in);
    free(F->tgt);
    free(F->x);
    free(F->bs);
    free(F->freq);
    free(F->bc);
    free(F->bp);
    free(F->tmp);
    memset(F, 0, sizeof *F);
}

static double sx_block(struct sx_fn *F, int b)
{
    int s = F->bs[b], e = F->bs[b + 1], n = e - s, i, j, nmma = 0;
    double t = 0, P;
    static double rdy[4][256];
    if (n <= 0)
        return 0;
    memcpy(F->tmp, F->in + s, (size_t)n * sizeof *F->tmp);
    ss_schedule_insns(F->tmp, 0, n, 0);
    memset(rdy, 0, sizeof rdy);
    for (i = 0; i < n; i++) {
        const struct sx_in *x = &F->x[s + i];
        double st = t;
        for (j = 0; j < x->ru.nu; j++) {
            const struct sass_reg *u = &x->ru.use[j];
            int k;
            for (k = u->n; k < u->n + u->w && k < 256; k++)
                if (rdy[u->kind & 3][k] > st)
                    st = rdy[u->kind & 3][k];
        }
        for (j = 0; j < x->ru.nd; j++) {
            const struct sass_reg *d = &x->ru.def[j];
            int k;
            for (k = d->n; k < d->n + d->w && k < 256; k++)
                rdy[d->kind & 3][k] = (x->fl & SF_VAR) ? st + x->lat : 0;
        }
        nmma += (x->fl & SF_MMA) != 0;
        t = st + (F->tmp[i].stall ? F->tmp[i].stall : 20);
    }
    /* (the pipes: a 16x8 product takes the tensor pipe 16 cycles, any instruction the issue slot one) */
    P = 16.0 * nmma > n ? 16.0 * nmma : n;
    F->bp[b] = F->W * P;
    return t;
}

/* the cycles of a warp's pass, the blocks weighed by their loops' depth: each block's single-warp time, or what the
   pipes allow the warps of a scheduler where that is longer */
static double sx_cost(struct sx_fn *F)
{
    double c = 0;
    int b;
    for (b = 0; b < F->nb; b++) {
        F->bc[b] = sx_block(F, b);
        c += F->freq[b] * (F->bc[b] > F->bp[b] ? F->bc[b] : F->bp[b]);
    }
    return c;
}

static int sx_build(struct sx_fn *F, const struct px_code *c, int nthr, int latg)
{
    int i, j, *lead, *depth, wpb, regs, bpsm;
    memset(F, 0, sizeof *F);
    F->n = c->n;
    F->in = (struct sass_insn *)malloc(((size_t)c->n + 1) * sizeof *F->in);
    F->tgt = (int *)malloc(((size_t)c->n + 1) * sizeof *F->tgt);
    F->x = (struct sx_in *)calloc((size_t)c->n + 1, sizeof *F->x);
    F->tmp = (struct sass_insn *)malloc(((size_t)c->n + 1) * sizeof *F->tmp);
    memcpy(F->in, c->in, (size_t)c->n * sizeof *F->in);
    memcpy(F->tgt, c->tgt, (size_t)c->n * sizeof *F->tgt);
    for (i = 0; i < c->n; i++)
        sx_classify(&c->in[i], c->tgt[i], &F->x[i], latg);
    lead = (int *)calloc((size_t)c->n + 2, sizeof *lead);
    depth = (int *)calloc((size_t)c->n + 2, sizeof *depth);
    lead[0] = 1;
    for (i = 0; i < c->n; i++)
        if (c->tgt[i] >= 0) {
            lead[c->tgt[i]] = 1;
            lead[i + 1] = 1;
            if (c->tgt[i] <= i) /* a loop [tgt, i] */
                for (j = c->tgt[i]; j <= i; j++)
                    depth[j]++;
        } else if (F->x[i].fl & SF_FENCE) {
            /* (EXIT, RET, BSYNC...: a block of their own does not change the order; ends of blocks) */
            char t[256], b[16];
            sass_print(&c->in[i], 0, t);
            sx_base(t, b);
            if (!strcmp(b, "EXIT") || !strcmp(b, "RET") || !strcmp(b, "BRA") || !strcmp(b, "BSYNC") || !strcmp(b, "CALL") || !strcmp(b, "BRX") ||
                !strcmp(b, "JMP") || !strcmp(b, "JMX") || !strcmp(b, "WARPSYNC") || !strcmp(b, "BAR"))
                lead[i + 1] = 1;
        }
    F->bs = (int *)malloc(((size_t)c->n + 2) * sizeof *F->bs);
    for (i = 0; i < c->n; i++)
        if (lead[i])
            F->bs[F->nb++] = i;
    F->bs[F->nb] = c->n;
    F->freq = (double *)malloc(((size_t)F->nb + 1) * sizeof *F->freq);
    F->bc = (double *)calloc((size_t)F->nb + 1, sizeof *F->bc);
    F->bp = (double *)calloc((size_t)F->nb + 1, sizeof *F->bp);
    for (i = 0; i < F->nb; i++) {
        int d = depth[F->bs[i]];
        double q = 1;
        while (d-- > 0 && q < 1e12)
            q *= 16;
        F->freq[i] = q;
    }
    free(lead);
    free(depth);
    /* (the warps of a scheduler: 4 to an SM, 64K registers, 48 warps at most) */
    wpb = (nthr + 31) / 32;
    regs = (c->nregs + 7) / 8 * 8;
    bpsm = 65536 / (regs * 32 * wpb > 0 ? regs * 32 * wpb : 1);
    if (bpsm * wpb > 48)
        bpsm = 48 / wpb;
    if (bpsm < 1)
        bpsm = 1;
    F->W = (bpsm * wpb + 3) / 4;
    if (F->W < 1)
        F->W = 1;
    return 0;
}

/* Moves the instruction at i to j (within its block), shifting those between. */
static void sx_move(struct sx_fn *F, int i, int j)
{
    struct sass_insn ti = F->in[i];
    struct sx_in tx = F->x[i];
    int tt = F->tgt[i];
    if (j < i) {
        memmove(F->in + j + 1, F->in + j, (size_t)(i - j) * sizeof *F->in);
        memmove(F->x + j + 1, F->x + j, (size_t)(i - j) * sizeof *F->x);
        memmove(F->tgt + j + 1, F->tgt + j, (size_t)(i - j) * sizeof *F->tgt);
    } else {
        memmove(F->in + i, F->in + i + 1, (size_t)(j - i) * sizeof *F->in);
        memmove(F->x + i, F->x + i + 1, (size_t)(j - i) * sizeof *F->x);
        memmove(F->tgt + i, F->tgt + i + 1, (size_t)(j - i) * sizeof *F->tgt);
    }
    F->in[j] = ti;
    F->x[j] = tx;
    F->tgt[j] = tt;
}

/* Annealing over the order of F's blocks for secs; F ends in the best order seen. Returns its cost. */
static double sx_anneal(struct sx_fn *F, double secs, int verbose)
{
    double c0 = sx_cost(F), best = c0, hot = 0, T, T0, t0 = sx_now(), el;
    double *wb = (double *)malloc(((size_t)F->nb + 1) * sizeof *wb), wsum = 0;
    struct sass_insn *bi = (struct sass_insn *)malloc(((size_t)F->n + 1) * sizeof *bi);
    struct sx_in *bx = (struct sx_in *)malloc(((size_t)F->n + 1) * sizeof *bx);
    double *bb = (double *)malloc(((size_t)F->nb + 1) * sizeof *bb);
    long it = 0, acc = 0;
    int b;
    memcpy(bi, F->in, (size_t)F->n * sizeof *bi);
    memcpy(bx, F->x, (size_t)F->n * sizeof *bx);
    for (b = 0; b < F->nb; b++)
        bb[b] = F->bc[b];
    for (b = 0; b < F->nb; b++)
        if (F->freq[b] * F->bc[b] > hot)
            hot = F->freq[b] * F->bc[b];
    /* (the blocks worth moving: within a hundredth of the costliest, with something to move) */
    for (b = 0; b < F->nb; b++) {
        wb[b] = F->bs[b + 1] - F->bs[b] > 2 && F->freq[b] * F->bc[b] >= hot / 100 ? F->freq[b] * F->bc[b] : 0;
        wsum += wb[b];
    }
    if (getenv("PX_SUPER_LOG"))
        for (b = 0; b < F->nb; b++)
            if (F->freq[b] * F->bc[b] >= hot / 100) {
                int i, nm = 0;
                for (i = F->bs[b]; i < F->bs[b + 1]; i++)
                    nm += (F->x[i].fl & SF_MMA) != 0;
                fprintf(stderr, "px_super: block %d [%d, %d) freq %.0f: %.0f cycles a warp, the pipes' bound %.0f, %d products\n", b, F->bs[b], F->bs[b + 1], F->freq[b], F->bc[b], F->bp[b], nm);
            }
    T0 = 0.001;
    while (wsum > 0 && (el = sx_now() - t0) < secs) {
        double r = sx_unif() * wsum, nc, d;
        int i, j, lo, hi, s, e, k, m;
        T = T0 * sx_expm(5.0 * el / secs); /* (to a 150th of T0 at the end) */
        for (b = 0; b < F->nb - 1 && r >= wb[b]; b++)
            r -= wb[b];
        if (!wb[b])
            continue;
        s = F->bs[b], e = F->bs[b + 1];
        /* a few moves at once, then one cost */
        m = 1 + (int)(sx_rand() % 3);
        {
            int mv[3][2], q, nm = 0;
            for (q = 0; q < m; q++) {
                i = s + (int)(sx_rand() % (unsigned)(e - s));
                if (F->x[i].fl & SF_FENCE)
                    continue;
                for (lo = i; lo > s && lo > i - 256 && !sx_dep(&F->x[lo - 1], &F->x[i]); lo--)
                    ;
                for (hi = i; hi < e - 1 && hi < i + 256 && !sx_dep(&F->x[i], &F->x[hi + 1]); hi++)
                    ;
                if (lo == hi)
                    continue;
                do
                    j = lo + (int)(sx_rand() % (unsigned)(hi - lo + 1));
                while (j == i);
                sx_move(F, i, j);
                mv[nm][0] = i, mv[nm][1] = j, nm++;
            }
            if (!nm)
                continue;
            it++;
            nc = sx_block(F, b);
            /* (the single warp's time, relative: what a move does to the latencies a block leaves to hide) */
            d = (nc - F->bc[b]) / (F->bc[b] > 1 ? F->bc[b] : 1);
            if (d <= 0 || sx_unif() < sx_expm(d / (T > 1e-12 ? T : 1e-12))) {
                F->bc[b] = nc;
                acc++;
                if (nc < bb[b] - 1e-9) {
                    bb[b] = nc;
                    memcpy(bi + s, F->in + s, (size_t)(e - s) * sizeof *bi);
                    memcpy(bx + s, F->x + s, (size_t)(e - s) * sizeof *bx);
                }
            } else
                for (k = nm - 1; k >= 0; k--)
                    sx_move(F, mv[k][1], mv[k][0]);
        }
    }
    /* (the best order seen; every block's best, which together are the best since blocks are costed apart) */
    memcpy(F->in, bi, (size_t)F->n * sizeof *bi);
    memcpy(F->x, bx, (size_t)F->n * sizeof *bx);
    best = sx_cost(F);
    if (verbose)
        fprintf(stderr, "px_super: annealing: %ld moves (%ld taken) in %.1f s, cost %.0f -> %.0f (%.2f%%), %d warps a scheduler\n", it, acc,
                sx_now() - t0, c0, best, 100.0 * (best - c0) / (c0 > 0 ? c0 : 1), (int)F->W);
    free(wb);
    free(bb);
    free(bi);
    free(bx);
    return best;
}

/* ---- control-bit variants, after sched.c ---- */

static int sx_ctl; /* 1: reuse flags; 2: no yield */
static const char *sx_kname;

/* the register fields of a, b and c (bits 24, 32, 64) as roles names them */
static int sx_slot(const struct sass_ru *ru, int pos, struct sass_reg *r)
{
    int i;
    for (i = 0; i < ru->nu; i++)
        if (ru->use[i].pos == pos && ru->use[i].kind == SASS_RK_R) {
            *r = ru->use[i];
            return 1;
        }
    return 0;
}

static void sx_post(const struct px_func *f, struct px_code *c)
{
    int i, k;
    static const int pos[3] = {24, 32, 64};
    if (!sx_ctl || strcmp(f->name, sx_kname))
        return;
    for (i = 0; i < c->n; i++) {
        struct sass_insn *a = &c->in[i];
        /* (bit 109 set takes stalls 1 to 11 only: 12 to 15 are written with it clear, docs/sass-sm120.md 4) */
        if ((sx_ctl & 2) && a->cls >= 0 && a->stall >= 1 && a->stall <= 11 && !a->noyield) {
            char t[256], b[16];
            sass_print(a, 0, t);
            sx_base(t, b);
            if (strcmp(b, "BRA") && strcmp(b, "EXIT") && strcmp(b, "BAR") && strcmp(b, "WARPSYNC") && strcmp(b, "BSYNC") && strcmp(b, "NANOSLEEP"))
                a->noyield = 1, a->ex = 0;
        }
    }
    if (!(sx_ctl & 1))
        return;
    for (i = 0; i + 1 < c->n; i++) {
        struct sass_insn *a = &c->in[i], *b = &c->in[i + 1];
        struct sass_ru ra, rb;
        char ta[256], tb[256], ba[16], bb[16];
        int set = 0, j;
        if (a->cls < 0 || b->cls < 0 || c->tgt[i] >= 0 || a->stall < 1 || a->stall > 11)
            continue;
        sass_print(a, 0, ta);
        sass_print(b, 0, tb);
        sx_base(ta, ba);
        sx_base(tb, bb);
        if (strcmp(ba, "HMMA") || strcmp(bb, "HMMA") || ta[0] == '@' || tb[0] == '@')
            continue;
        /* (the same shape of product: the text up to the first operand) */
        if (strcspn(ta, " ") != strcspn(tb, " ") || strncmp(ta, tb, strcspn(ta, " ")))
            continue;
        for (j = 0; j < c->n; j++)
            if (c->tgt[j] == i + 1)
                break;
        if (j < c->n)
            continue;
        sass_roles(a, &ra);
        sass_roles(b, &rb);
        for (k = 0; k < 2; k++) { /* (A and B fragments; not the sums) */
            struct sass_reg x, y;
            int d, clob = 0;
            if (!sx_slot(&ra, pos[k], &x) || !sx_slot(&rb, pos[k], &y) || x.n != y.n || x.w != y.w)
                continue;
            for (d = 0; d < ra.nd; d++)
                clob |= sx_ovl(&ra.def[d], &x);
            if (!clob)
                set |= 1 << k;
        }
        if (set) {
            a->noyield = 1;
            a->ex = (a->ex | (unsigned)set) & 7;
        }
    }
}

/* ---- compiling under switches, and with a given code ---- */

static const char *sx_target;
static struct px_code sx_cap;   /* the target's code as px_compile made it (PX: capture) */
static int sx_capd;
static const struct px_code *sx_give; /* not 0: the target's code is this */
static int sx_capf; /* the target was seen; sx_nthr: its threads a block (.maxntid, else 256) */
static int sx_nthr;

/* other kernels of the texts: compiled once */
#define SX_NOTHER 16
static struct {
    char name[128];
    struct px_code c;
} sx_other[SX_NOTHER];
static int sx_nother;

static void sx_copy(struct px_code *d, const struct px_code *s)
{
    *d = *s;
    d->in = (struct sass_insn *)malloc(((size_t)s->n + 1) * sizeof *d->in);
    d->tgt = (int *)malloc(((size_t)s->n + 1) * sizeof *d->tgt);
    memcpy(d->in, s->in, (size_t)s->n * sizeof *d->in);
    memcpy(d->tgt, s->tgt, (size_t)s->n * sizeof *d->tgt);
}

static int sx_code(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err)
{
    int i, r;
    if (!strcmp(f->name, sx_target)) {
        sx_capf = 1;
        sx_nthr = f->maxntid[0] ? (int)(f->maxntid[0] * (f->maxntid[1] ? f->maxntid[1] : 1) * (f->maxntid[2] ? f->maxntid[2] : 1)) : 256;
        if (sx_give) {
            sx_copy(out, sx_give);
            return 1;
        }
        r = px_compile(m, f, out, err);
        if (r) {
            if (sx_capd)
                px_code_free(&sx_cap);
            sx_copy(&sx_cap, out);
            sx_capd = 1;
        }
        return r;
    }
    for (i = 0; i < sx_nother; i++)
        if (!strcmp(sx_other[i].name, f->name)) {
            sx_copy(out, &sx_other[i].c);
            return 1;
        }
    r = px_compile(m, f, out, err);
    if (r && sx_nother < SX_NOTHER && strlen(f->name) < 128) {
        strcpy(sx_other[sx_nother].name, f->name);
        sx_copy(&sx_other[sx_nother++].c, out);
    }
    return r;
}

/* the cubin of the texts with the target's code given (give) or compiled (and captured); ctl its variant */
static int sx_cubin(const char *const *text, int ntext, const struct px_code *give, int ctl, unsigned char **img, size_t *len,
                    char *why)
{
    int r;
    int (*c0)(const struct px_module *, const struct px_func *, struct px_code *, const char **) = px_cubin_code;
    void (*p0)(const struct px_func *, struct px_code *) = px_cubin_post;
    sx_give = give;
    sx_ctl = ctl;
    sx_kname = sx_target;
    px_cubin_code = sx_code;
    px_cubin_post = sx_post;
    r = px_cubin(text, ntext, img, len, 0, why);
    px_cubin_code = c0;
    px_cubin_post = p0;
    sx_give = 0;
    sx_ctl = 0;
    return r;
}

static unsigned long sx_hash(const struct px_code *c)
{
    unsigned long h = 1469598103934665603ul;
    int i;
    for (i = 0; i < c->n; i++) {
        sass_u64 lo, hi;
        sass_encode(&c->in[i], &lo, &hi);
        h = (h ^ lo) * 1099511628211ul;
        h = (h ^ hi) * 1099511628211ul;
    }
    return h ^ (unsigned long)c->nregs;
}

/* px's switches the search tries, one at a time, then those that helped together (not PX_SCHEDS2R: a wrong
   result in nwc's act_quant test, docs/sass-sm120.md round 4) */
static const char *const sx_knobs[][2] = {
    {"PX_SCHEDV", "3"},     {"PX_SCHEDV", "4"},      {"PX_LS_K", "4"},       {"PX_LS_K", "16"},       {"PX_LS_LATG", "150"},
    {"PX_LS_LATG", "800"},  {"PX_LS_SOFT", "40"},    {"PX_LS_MARGIN", "6"},  {"PX_LS_NOOCC", "1"},    {"PX_NOUNROLL4", "1"},
    {"PX_UNROLL4RR", "1"},  {"PX_LDHOISTW", "16"},   {"PX_LDHOISTW", "256"}, {"PX_NOLDHOIST", "1"},   {"PX_PIPE2", "1"},
    {"PX_NOREGION", "1"},   {0, 0}};

struct sx_cand {
    unsigned char *img;
    size_t len;
    double us;
    char label[200];
};

/* times img; keeps it in *best if faster. Returns the timer's answer. */
static int sx_try(px_super_timer timer, void *ctx, unsigned char *img, size_t len, const char *label, struct sx_cand *best,
                  struct px_super_res *res, double *us, int verbose)
{
    double t = 0;
    int r = timer(ctx, img, len, &t);
    res->tried++;
    if (r == 1)
        res->wrong++;
    if (verbose)
        fprintf(stderr, "px_super: %-40s %s %.1f us\n", label, r == 0 ? "" : r == 1 ? "WRONG" : "FAILED", r == 0 ? t * 1e6 : 0.0);
    if (us)
        *us = r == 0 ? t : 1e30;
    if (r == 0 && t < best->us) {
        free(best->img);
        best->img = img;
        best->len = len;
        best->us = t;
        snprintf(best->label, sizeof best->label, "%s", label);
        return 0;
    }
    free(img);
    return r;
}

static void sx_reset(void)
{
    int i;
    for (i = 0; i < sx_nother; i++)
        px_code_free(&sx_other[i].c);
    sx_nother = 0;
    if (sx_capd)
        px_code_free(&sx_cap);
    sx_capd = 0;
    px_env_clear();
}

int px_super(const char *const *text, int ntext, const char *kname, const struct px_super_opt *o, px_super_timer timer,
             void *ctx, struct px_super_res *res, char *why)
{
    struct sx_cand best;
    struct px_code base, cur;
    unsigned char *img, *bimg;
    size_t len, blen;
    double us, tbase, tk[64];
    unsigned long seen[96];
    int nseen = 0, k, r = 0, good[64], ngood = 0, ch;
    char lab[300], klab[200];
    memset(res, 0, sizeof *res);
    memset(&best, 0, sizeof best);
    best.us = 1e30;
    sx_rng = o->seed ? o->seed : 88172645463325252ul;
    sx_target = kname;
    sx_reset();
    /* (the baseline: as MCUDA_SASS=own has it) */
    if (sx_cubin(text, ntext, 0, 0, &img, &len, why) < 0 || !sx_capd) {
        sprintf(why, "%s: not compiled", kname);
        sx_reset();
        return -1;
    }
    sx_copy(&base, &sx_cap);
    seen[nseen++] = sx_hash(&base);
    bimg = (unsigned char *)malloc(len);
    memcpy(bimg, img, len);
    blen = len;
    r = sx_try(timer, ctx, img, len, "own", &best, res, &tbase, o->verbose);
    if (r) {
        sprintf(why, "the baseline: %s", r == 1 ? "no reference" : "does not run");
        px_code_free(&base);
        free(bimg);
        sx_reset();
        return r == 2 ? 2 : -1;
    }
    res->base_us = tbase;
    cur = base;
    /* 1. px's switches. PX_SUPER_KNOBS="A=1 B=2;C=3": these settings instead, each the switches before a ';' together
       (for measuring a change of px's on the kernel's own inputs: MCUDA_SUPER_LOG=2 prints each one's time) */
    if (o->knobs && getenv("PX_SUPER_KNOBS") && r != 2) {
        const char *q = getenv("PX_SUPER_KNOBS");
        int nk;
        while (*q && r != 2) {
            char one[300], *w;
            size_t n = strcspn(q, ";");
            if (n >= sizeof one)
                n = sizeof one - 1;
            memcpy(one, q, n);
            one[n] = 0;
            q += strcspn(q, ";");
            if (*q)
                q++;
            px_env_clear();
            for (w = one, nk = 0; *w;) {
                /* (each switch in a buffer of its own that outlives the compile: px_env_set keeps the pointers -
                   with one buffer for all, "PX_LDHOISTW=600 PX_LDREGS=96" was PX_LDREGS alone, the first's name
                   overwritten by the second's) */
                static char nms[16][100];
                char *nm = nms[nk], *eq;
                size_t m = strcspn(w, " ");
                if (m > 0 && m < sizeof nms[0] && nk < 16) {
                    memcpy(nm, w, m);
                    nm[m] = 0;
                    if ((eq = strchr(nm, '=')) != 0) {
                        *eq = 0;
                        px_env_set(nm, eq + 1);
                        nk++;
                    }
                }
                w += m;
                while (*w == ' ')
                    w++;
            }
            if (sx_cubin(text, ntext, 0, 0, &img, &len, why) < 0 || !sx_capd)
                continue;
            snprintf(lab, sizeof lab, "[%.250s]", one);
            r = sx_try(timer, ctx, img, len, lab, &best, res, &us, o->verbose);
        }
        /* (only measured: our code stays as it is) */
        px_env_clear();
        res->best_us = tbase;
        strcpy(res->label, "own");
        px_code_free(&base);
        free(bimg);
        free(best.img);
        sx_reset();
        return r == 2 ? 2 : 0;
    }
    for (k = 0; o->knobs && sx_knobs[k][0] && r != 2; k++) {
        unsigned long h;
        int j;
        px_env_clear();
        px_env_set(sx_knobs[k][0], sx_knobs[k][1]);
        tk[k] = 1e30;
        if (sx_cubin(text, ntext, 0, 0, &img, &len, why) < 0 || !sx_capd)
            continue;
        h = sx_hash(&sx_cap);
        for (j = 0; j < nseen && seen[j] != h; j++)
            ;
        if (j < nseen) {
            free(img);
            continue;
        }
        if (nseen < 96)
            seen[nseen++] = h;
        sprintf(lab, "%s=%s", sx_knobs[k][0], sx_knobs[k][1]);
        r = sx_try(timer, ctx, img, len, lab, &best, res, &us, o->verbose);
        tk[k] = us;
        if (us < tbase * 0.99 && ngood < 64)
            good[ngood++] = k;
    }
    /* (those that helped, together: the best of each name) */
    if (ngood > 1 && r != 2) {
        int j, i, m = 0;
        char *w = lab;
        px_env_clear();
        for (i = 0; i < ngood; i++) {
            int bi = good[i];
            for (j = 0; j < ngood && bi >= 0; j++)
                if (!strcmp(sx_knobs[good[j]][0], sx_knobs[bi][0]) && tk[good[j]] < tk[bi])
                    bi = -1;
            if (bi < 0)
                continue;
            px_env_set(sx_knobs[bi][0], sx_knobs[bi][1]);
            w += sprintf(w, "%s%s=%s", m++ ? " " : "", sx_knobs[bi][0], sx_knobs[bi][1]);
        }
        if (m > 1 && sx_cubin(text, ntext, 0, 0, &img, &len, why) >= 0 && sx_capd)
            r = sx_try(timer, ctx, img, len, lab, &best, res, &us, o->verbose);
    }
    /* the code of the fastest so far, to anneal from */
    if (strcmp(best.label, "own")) {
        /* (compiled again under its switches, to have its code) */
        char *p, l2[200];
        px_env_clear();
        strcpy(l2, best.label);
        for (p = strtok(l2, " "); p; p = strtok(0, " ")) {
            char *eq = strchr(p, '=');
            for (k = 0; sx_knobs[k][0]; k++)
                if (eq && (size_t)(eq - p) == strlen(sx_knobs[k][0]) && !strncmp(p, sx_knobs[k][0], (size_t)(eq - p)) && !strcmp(eq + 1, sx_knobs[k][1]))
                    px_env_set(sx_knobs[k][0], sx_knobs[k][1]);
        }
        if (sx_cubin(text, ntext, 0, 0, &img, &len, why) >= 0 && sx_capd) {
            free(img);
            sx_copy(&cur, &sx_cap);
        }
    }
    /* 2. annealing over the order, 3. control bits */
    snprintf(klab, sizeof klab, "%s", strcmp(best.label, "own") ? best.label : "");
    for (ch = 0; ch < o->chains && r != 2 && sx_capf; ch++) {
        struct sx_fn F;
        struct px_code c;
        double c0;
        int v;
        char pre[240];
        sx_build(&F, &cur, sx_nthr, 300);
        c0 = sx_cost(&F);
        sx_anneal(&F, o->secs / (o->chains > 0 ? o->chains : 1), o->verbose);
        c = cur;
        c.in = F.in;
        c.tgt = F.tgt;
        snprintf(pre, sizeof pre, "%.100s%sorder %d (%.1f%%)", klab, klab[0] ? " + " : "", ch,
                 100.0 * (sx_cost(&F) - c0) / (c0 > 0 ? c0 : 1));
        for (v = 0; v < (o->ctl ? 3 : 1) && r != 2; v++) {
            static const char *const vn[] = {"", " + reuse", " + reuse + noyield"};
            const char *b0 = 0;
            if (sx_cubin(text, ntext, &c, v == 0 ? 0 : v == 1 ? 1 : 3, &img, &len, why) < 0)
                break;
            (void)b0;
            snprintf(lab, sizeof lab, "%s%s", pre, vn[v]);
            r = sx_try(timer, ctx, img, len, lab, &best, res, &us, o->verbose);
        }
        sx_free(&F);
        sx_rng += 0x9e3779b97f4a7c15ul;
    }
    if (cur.in != base.in)
        px_code_free(&cur);
    px_code_free(&base);
    sx_reset();
    if (r == 2)
        sprintf(why, "a candidate does not run");
    /* (a last word between the best and the baseline, each timed again: the noise of a shared device) */
    if (r != 2 && best.img && strcmp(best.label, "own")) {
        double a = 1e30, b2 = 1e30, t;
        int i;
        for (i = 0; i < 3; i++) {
            if (timer(ctx, bimg, blen, &t) == 0 && t < b2)
                b2 = t;
            if (timer(ctx, best.img, best.len, &t) == 0 && t < a)
                a = t;
        }
        if (o->verbose)
            fprintf(stderr, "px_super: again: own %.1f us, %s %.1f us\n", b2 * 1e6, best.label, a * 1e6);
        res->base_us = b2 < tbase ? b2 : tbase;
        best.us = a;
        if (a >= b2 * 0.99)
            strcpy(best.label, "own"), best.us = b2;
    }
    free(bimg);
    res->best_us = strcmp(best.label, "own") ? best.us : res->base_us;
    snprintf(res->label, sizeof res->label, "%s", best.label);
    if (!strcmp(best.label, "own")) {
        free(best.img);
        best.img = 0;
    }
    res->img = best.img;
    res->len = best.len;
    return r == 2 ? 2 : 0;
}

int px_super_static(const char *const *text, int ntext, const char *kname, double secs, unsigned seed, double *before,
                    double *after, unsigned char **img, size_t *len, char *why)
{
    struct sx_fn F;
    struct px_code c;
    int r;
    sx_rng = seed ? seed : 88172645463325252ul;
    sx_target = kname;
    sx_reset();
    if (sx_cubin(text, ntext, 0, 0, img, len, why) < 0 || !sx_capd || !sx_capf) {
        if (!why[0])
            sprintf(why, "%s: not compiled", kname);
        sx_reset();
        return -1;
    }
    free(*img);
    sx_build(&F, &sx_cap, sx_nthr, 300);
    *before = sx_cost(&F);
    *after = sx_anneal(&F, secs, 1);
    c = sx_cap;
    c.in = F.in;
    c.tgt = F.tgt;
    r = sx_cubin(text, ntext, &c, 0, img, len, why);
    sx_free(&F);
    sx_reset();
    return r < 0 ? -1 : 0;
}

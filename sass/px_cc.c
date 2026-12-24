/* px_cc.c - our own ptxas, end to end for the kernels all of whose statements are selected: PTX text to
 * instructions (px_parse, px_isel, px_ra, px_asm), and the instructions into a cubin.
 *
 * The cubin is still one ptxas made from the same PTX (px_install): its sections describe the kernel's
 * parameters, constants and shared memory, which are the same for our code, and what describes the code is
 * rewritten: the section's size and the symbol's, the register count, the places of the EXITs and of the
 * reads of SR_CgaCtaId. A kernel whose attributes name places in the code that are not understood here
 * keeps ptxas's code. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "px.h"
#include "px_isel.h"
#include "px_asm.h"
#include "sched.h"
#include "px_cc.h"
#include "cubin.h"
#include "pass.h"
#include "px_sm8x.h"
#include "remark.h"

void px_code_free(struct px_code *c)
{
    free(c->in);
    free(c->tgt);
    c->in = 0;
    c->tgt = 0;
}

static int cc_ldl, cc_s2r; /* px_compile1's: the loads from the frame and the S2R SR_CTAID.x of what it made */
static double cc_wfr; /* (and its loads and stores of the frame, each 8 times for every loop around it) */

static int px_compile1b(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err);
static int px_cc_force3; /* px_compile1: the order of PX_SCHEDV=3 for all of this function */

/* Where nothing fits the registers .maxntid and .minnctapersm leave - the matrix products' packs are not put
   in the frame, and nwc's bf16 conv kernel for 64 -> 48 channels has 156 of their registers alive at once for
   78 (256 threads, 3 blocks) - once more without .minnctapersm: a hint of how many blocks should run at once,
   which ptxas keeps to by spilling the products' sums; here fewer blocks run. PX_NOMINCTATRY. */
/* the cycles the code stalls for, as sched.c schedules it, straight through (loops not weighed) */
static long px_stallsum(const struct px_code *c)
{
    struct sass_insn *in = (struct sass_insn *)malloc(((size_t)c->n + 1) * sizeof *in);
    long s = 0, ns = 0;
    int j;
    memcpy(in, c->in, (size_t)c->n * sizeof *in);
    ss_pick = 1;
    ss_schedule_insns(in, c->tgt, c->n, &ns);
    ss_pick = 0;
    for (j = 0; j < c->n; j++)
        s += (long)in[j].stall;
    free(in);
    return s;
}

static int px_compile1c(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err);

/* What px_compile1 weighs two orders by: the cycles the code stalls for as sched.c schedules it, each 8 times for
   every loop around it (to 4 deep: a branch back to an earlier instruction makes the ones between a loop), each
   load or store of the frame PX_PICKLDL (40) cycles as well, weighed so too; over the blocks that fit on a
   multiprocessor by the registers (the threads of .maxntid; 1 where it does not say), at most 4. */
static double px_pickcost(const struct px_func *f, const struct px_code *c)
{
    struct sass_insn *in = (struct sass_insn *)malloc(((size_t)c->n + 1) * sizeof *in);
    int *dd = (int *)calloc((size_t)c->n + 2, sizeof(int)), j, d = 0, q;
    long ns = 0, thr = 1, b = 1;
    double s = 0, ldl = getenv("PX_PICKLDL") ? atof(getenv("PX_PICKLDL")) : 40;
    memcpy(in, c->in, (size_t)c->n * sizeof *in);
    ss_pick = 1;
    ss_schedule_insns(in, c->tgt, c->n, &ns);
    ss_pick = 0;
    for (j = 0; j < c->n; j++)
        if (c->tgt && c->tgt[j] >= 0 && c->tgt[j] <= j) {
            dd[c->tgt[j]]++;
            dd[j + 1]--;
        }
    {
        /* (PX_PICKSB: the cycles also wait for the scoreboard - each instruction issues when the stall before it
           has passed and the counters it waits for are free, a counter free some cycles after what set it issued
           as its kind has them: a load from global memory 300, of shared memory or the frame 30, a product of
           tensors 30, the rest 20; straight through, a loop's first round waiting for the loads before it) */
        double t = 0, br[8] = {0, 0, 0, 0, 0, 0, 0, 0};
        int sb = getenv("PX_PICKSB") != 0;
        for (j = 0; j < c->n; j++) {
            double wt = 1, x = (double)in[j].stall, t0 = t;
            const char *cn = in[j].cls >= 0 ? sass_classes[in[j].cls].name : "";
            d += dd[j];
            for (q = 0; q < d && q < 4; q++)
                wt *= 8;
            if (sb) {
                int k;
                double lat = !strncmp(cn, "LDG", 3) || !strncmp(cn, "LD.", 3) || !strncmp(cn, "LD ", 3) ? 300
                             : !strncmp(cn, "LDS", 3) || !strncmp(cn, "LDL", 3) || !strncmp(cn, "HMMA", 4) || !strncmp(cn, "QMMA", 4) ? 30 : 20;
                for (k = 0; k < 6; k++)
                    if ((in[j].wait >> k) & 1 && br[k] > t)
                        t = br[k];
                if (in[j].wbar < 6 && br[in[j].wbar] < t + lat)
                    br[in[j].wbar] = t + lat;
                if (in[j].rbar < 6 && br[in[j].rbar] < t + 6)
                    br[in[j].rbar] = t + 6;
                t += x;
                x = t - t0;
            }
            if (!strncmp(cn, "LDL", 3) || !strncmp(cn, "STL", 3))
                x += ldl;
            s += wt * x;
        }
    }
    for (j = 0; j < 3; j++)
        if (f->maxntid[j])
            thr *= (long)f->maxntid[j];
    if (f->maxntid[0]) {
        long w = (thr + 63) / 64 * 2;
        b = 65536 / (w * 32 * (((c->nregs < 2 ? 2 : c->nregs) + 2 + 7) / 8 * 8));
        if (b < 1)
            b = 1;
        if (b > 4)
            b = 4;
    }
    free(in);
    free(dd);
    return s / (double)b;
}

/* The list scheduler's order (PX_SCHEDV=4) and that of PX_SCHEDV=3 are both made, and the first is kept unless its
   stall sum is more than PX_LS_PICK percent (110) of the other's: nwc's bf16 weight gradient at C=64 was 10% slower
   with it, its stall sum 19% higher; where the sums are within some percent, the list order was the faster one in
   every kernel timed. Only where PX_SCHEDV is not set. Under PX_FAST too (PX_FAST_NOPICK: not): it costs a second
   selection and allocation, about twice the time of one, where taking the list order unweighed made nwc's bf16 dconv
   32x32 at 128^3 on the B300 23.5 ms against 11.0 (ptxas 6.4): its stall sum was 21% higher. */
/* PX_FAST=1: each kernel made once - none of the tries below for a faster kernel (the other scheduler order, fewer
   registers, the other look ahead, S2R kept, the frame's regions; the other scheduler order is still made and
   weighed, px_compile1), each a whole selection and allocation again: nwc's
   largest test modules 25 times faster to make (1.7 s for 44), about ptxas's time; the code is correct the same, only
   maybe slower to run. For what is compiled often and run little (test suites). */
int px_fast(void)
{
    static int v = -1;
    if (v < 0)
        v = getenv("PX_FAST") && atoi(getenv("PX_FAST")) > 0;
    return v;
}

/* px_compile1t's: the most instructions a kernel held to fewer registers under PX_FAST has (0: PX_FASTTIGHT), and
   whether the loop for one block more is left out */
static int px_cc_tight, px_cc_notb;

static int px_fasttight(void)
{
    static int v = -1;
    if (v < 0)
        v = getenv("PX_FASTTIGHT") ? atoi(getenv("PX_FASTTIGHT")) : 1500;
    return px_cc_tight ? px_cc_tight : v;
}

static int px_cc_forcesv = -1; /* px_compile1's: the order px_isel makes for this whole making (px_isel_forcesv) */

/* the loads and stores of the frame in c */
static int px_codelocal(const struct px_code *c)
{
    int j, n = 0;
    for (j = 0; j < c->n; j++)
        n += c->in[j].cls >= 0 && (!strncmp(sass_classes[c->in[j].cls].name, "LDL", 3) || !strncmp(sass_classes[c->in[j].cls].name, "STL", 3));
    return n;
}

static int px_compile1p(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err);
static int px_compile1t(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err);
/* (px_pickcost of the code px_compile1p kept: px_compile1 weighs it again where it has frame operations) */
static const void *k1_in;
static int k1_n;
static const struct px_func *k1_f;
static double k1_cost;

/* Where what px_compile1p made reads or writes the frame, the kernel is made in the PTX's order (PX_SCHEDV=0) and
   in order 1 as well, and the one px_pickcost weighs least is kept: the orders that move loads up (3) or schedule
   lists (4) keep more alive at once. winding's Winograd bf16 dconv q44b6c1415ef18e5a: order 4 126 registers and
   131 loads / 71 stores of the frame, order 0 102 and none (ptxas 128, 15 loads); its bf16 dgrad 116 loads in
   order 4, 3 in order 1. PX_NOSVTRY: not; not under PX_SCHEDV. */
static int px_compile1k(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err);
static int px_compile1(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err)
{
    int r;
    px_isel_keep(1);
    r = px_compile1k(m, f, out, err);
    /* (PX_RAFULL: made with every register the threads may have; where that still needs a frame the count stated is
       two more, over the limit - made again with the 2 kept back, as before) */
    px_isel_keep(0);
    return r;
}
static int px_compile1k(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err)
{
    struct px_code c2;
    const char *e2 = 0;
    int r, r2, sv, nl, ldl, s2r;
    double k1, k2, wfr;
    k1_in = 0;
    r = px_compile1t(m, f, out, err);
    if (!r || getenv("PX_SCHEDV") || getenv("PX_NOSVTRY") || !(nl = px_codelocal(out)))
        return r;
    k1 = k1_in && k1_in == (const void *)out->in && k1_n == out->n && k1_f == f ? k1_cost : px_pickcost(f, out);
    ldl = cc_ldl, s2r = cc_s2r, wfr = cc_wfr; /* (what the callers ask of the one kept) */
    for (sv = 0; sv <= 1; sv++) {
        px_cc_forcesv = sv;
        r2 = px_compile1c(m, f, &c2, &e2);
        px_cc_forcesv = -1;
        if (!r2)
            continue;
        k2 = px_pickcost(f, &c2);
        if (getenv("PX_LSLOG"))
            fprintf(stderr, "px: %s: frame operations %d: weighed %.0f (%d registers); order %d: %.0f (%d registers, %d frame operations)\n",
                    f->name, nl, k1, out->nregs, sv, k2, c2.nregs, px_codelocal(&c2));
        if (k2 < k1) {
            px_code_free(out);
            *out = c2;
            k1 = k2;
            ldl = cc_ldl, s2r = cc_s2r, wfr = cc_wfr;
        } else
            px_code_free(&c2);
    }
    cc_ldl = ldl, cc_s2r = s2r, cc_wfr = wfr;
    return r;
}

/* The PTX order's selection and registers (order 3) that px_compile1d makes first, for the list scheduler's register
   limit, kept while px_compile1p makes the kernel in both orders: its order-3 making selects and allocates the same
   again, under the same switches (p3_flags), and takes the one kept instead (a sixth of own SASS's time, the cubins as
   before). p3_keep: px_compile1p is making both. */
#define P3_NFL 19
static struct {
    struct px_mfunc *o;
    const struct px_func *f;
    int fl[P3_NFL], lsused;
} p3;
static int p3_keep;
static void p3_flags(int *v)
{
    v[0] = px_isel_nopweb, v[1] = px_isel_noweb, v[2] = px_isel_noldhoist, v[3] = px_isel_nols, v[4] = px_isel_lsrmax;
    v[5] = px_isel_loopm0, v[6] = px_isel_nopack, v[7] = px_isel_safe, v[8] = px_isel_forcesv, v[9] = px_isel_reach;
    v[10] = px_ra_nomincta, v[11] = px_ra_noregion, v[12] = px_ra_maxreg, v[13] = px_ra_s2r, v[14] = px_isel_nocoal;
    v[15] = px_env_gen, v[16] = sass_sm, v[17] = px_isel_lscut, v[18] = px_ra_nofull;
}
static void p3_drop(void)
{
    if (p3.o)
        px_mfree(p3.o);
    p3.o = 0;
    p3.f = 0;
}

static int k1_order3; /* px_compile1p kept the PTX's order */
static int px_compile1p(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err)
{
    struct px_code c3;
    const char *err3 = 0;
    long s4, s3;
    double k4, k3;
    int r, r3, pick = getenv("PX_LS_PICK") ? atoi(getenv("PX_LS_PICK")) : 110;
    k1_order3 = 0;
    if (getenv("PX_SCHEDV") || px_isel_schedv(f) != 4 || pick <= 0 || (px_fast() && getenv("PX_FAST_NOPICK")))
        return px_compile1c(m, f, out, err);
    p3_keep = 1;
    r = px_compile1c(m, f, out, err);
    p3_keep = 0;
    if (!r) {
        p3_drop();
        return 0;
    }
    px_cc_force3 = 1;
    r3 = px_compile1c(m, f, &c3, &err3);
    px_cc_force3 = 0;
    p3_drop();
    k1_in = 0;
    if (!r3)
        return r;
    /* (the stall sums only where they are read: each schedules the code once more, as px_pickcost does) */
    s4 = s3 = 0;
    if (getenv("PX_PICKOLD") || getenv("PX_LSLOG")) {
        s4 = px_stallsum(out);
        s3 = px_stallsum(&c3);
    }
    k4 = px_pickcost(f, out);
    k3 = px_pickcost(f, &c3);
    if (getenv("PX_LSLOG"))
        fprintf(stderr, "px: %s: stall sums: list order %ld, order 3 %ld; weighed: %.0f, %.0f (%d registers, %d)\n", f->name, s4, s3, k4, k3,
                out->nregs, c3.nregs);
    if (getenv("PX_PICKOLD") ? s4 * 100 > s3 * pick : k4 * 100 > k3 * pick) {
        if (perf_remark_on())
            perf_remark(f->name, "sass-list-order-dropped", -1, 0,
                        "the list scheduler's order would stall more than the PTX's order (stall sums %ld and %ld): the PTX "
                        "order is used; fix: nothing in the source - the scheduler's own weighing (own SASS)", s4, s3);
        px_code_free(out);
        *out = c3;
        k1_in = out->in, k1_n = out->n, k1_f = f, k1_cost = k3;
        k1_order3 = 1;
    } else {
        px_code_free(&c3);
        k1_in = out->in, k1_n = out->n, k1_f = f, k1_cost = k4;
    }
    return r;
}

/* PX_FAST and a kernel of more than PX_FASTTIGHT instructions: px_compile1d's tries for fewer registers are not made for
   it, and nwc's large stores ran one block for three. They are made here, without the loop for one block more and with
   it, each in the order px_compile1p kept, and taken only where px_pickcost - the stalls over the blocks that fit -
   weighs less than PX_TIGHTPICK percent (95) of the best so far. That loop alone looks at the instructions and not at
   their stalls: the ink net's 32x64x16777216 GEMM went from 216 registers to 168 for a block its launch did not have,
   9.9 -> 30.0 ms. PX_NOTIGHTPICK: not; not above PX_TIGHTMAX instructions (20000). */
static struct { /* what a kernel's first px_compile1t kept (0 neither, 1 one block more, 2 fewer registers) */
    char name[128];
    int n, sm, env, kept;
} k1_t;
static int px_compile1t(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err)
{
    struct px_code c2;
    const char *e2 = 0;
    int r = px_compile1p(m, f, out, err), w, ldl, s2r, order3, seen;
    const int pick = getenv("PX_TIGHTPICK") ? atoi(getenv("PX_TIGHTPICK")) : 95;
    const int most = getenv("PX_TIGHTMAX") ? atoi(getenv("PX_TIGHTMAX")) : 20000;
    double k1, k2, wfr;
    if (!r || !px_fast() || !f->maxntid[0] || getenv("PX_FAST_NOPICK") || getenv("PX_NOTIGHTPICK") || getenv("PX_NOTIGHT") ||
        getenv("PX_SCHEDV") || out->n <= px_fasttight() || out->n > most)
        return r;
    /* (four blocks fit already, the most px_pickcost counts: nothing to win) */
    if (65536 / ((((long)f->maxntid[0] * (f->maxntid[1] ? f->maxntid[1] : 1) * (f->maxntid[2] ? f->maxntid[2] : 1) + 63) / 64 * 64) * ((out->nregs + 2 + 7) / 8 * 8)) >= 4)
        return r;
    /* (not a kernel with a tensor product: its blocks share the unit they wait for, which px_pickcost's division by them
       does not know. nwc's bf16 dconv 32x32 at 192^3: 76 registers and three blocks weighed 7% less than 124 and two, and
       took 10.8 ms for 8.3; for an fp8 or fp4 one px_compile1d makes neither try) */
    for (w = 0; w < f->nst; w++)
        if (f->st[w].name && !strncmp(f->st[w].name, "mma.", 4))
            return r;
    /* (px_compile_in makes a kernel two to eleven times: decided at the first, only the kind kept then is made after) */
    seen = k1_t.name[0] && !strncmp(k1_t.name, f->name, sizeof k1_t.name - 1) && k1_t.n == f->nst && k1_t.sm == sass_sm && k1_t.env == px_env_gen;
    if (!seen) {
        memset(k1_t.name, 0, sizeof k1_t.name);
        strncpy(k1_t.name, f->name, sizeof k1_t.name - 1);
        k1_t.n = f->nst, k1_t.sm = sass_sm, k1_t.env = px_env_gen, k1_t.kept = 0;
    } else if (!k1_t.kept)
        return r;
    k1 = k1_in && k1_in == (const void *)out->in && k1_n == out->n && k1_f == f ? k1_cost : px_pickcost(f, out);
    ldl = cc_ldl, s2r = cc_s2r, wfr = cc_wfr, order3 = k1_order3;
    for (w = 1; w >= 0; w--) {
        if (seen && k1_t.kept != w + 1)
            continue;
        px_cc_tight = most, px_cc_notb = w, px_cc_force3 = order3;
        r = px_compile1c(m, f, &c2, &e2);
        px_cc_tight = px_cc_notb = px_cc_force3 = 0;
        if (!r)
            continue;
        k2 = px_pickcost(f, &c2);
        if (getenv("PX_LSLOG"))
            fprintf(stderr, "px: %s: %s: weighed %.0f (%d registers), kept so far %.0f (%d registers)\n", f->name,
                    w ? "fewer registers" : "one block more", k2, c2.nregs, k1, out->nregs);
        if (k2 * 100 < k1 * pick) {
            px_code_free(out);
            *out = c2;
            k1 = k2;
            ldl = cc_ldl, s2r = cc_s2r, wfr = cc_wfr;
            if (!seen)
                k1_t.kept = w + 1;
        } else
            px_code_free(&c2);
    }
    cc_ldl = ldl, cc_s2r = s2r, cc_wfr = wfr;
    k1_in = out->in, k1_n = out->n, k1_f = f, k1_cost = k1;
    return 1;
}

static int px_compile1c(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err)
{
    int r;
    px_ra_nomincta = 0;
    r = px_compile1b(m, f, out, err);
    if (!r && f->minnctapersm > 1 && f->entry && !getenv("PX_NOMINCTATRY") && *err && strstr(*err, "more registers alive")) {
        px_ra_nomincta = 1;
        r = px_compile1b(m, f, out, err);
        if (r && perf_remark_on())
            perf_remark(f->name, "occupancy-mincta-dropped", -1, 0,
                        ".minnctapersm %u (__launch_bounds__'s second argument) does not fit the registers the kernel keeps "
                        "alive: compiled without it, so fewer blocks run at once (%d registers); fix: fewer values alive "
                        "at once per thread (a smaller tile per thread, less unrolling), or ask for fewer blocks",
                        f->minnctapersm, out->nregs);
        if (getenv("PX_TIGHTLOG"))
            fprintf(stderr, "mincta: %s: without .minnctapersm %u: %s\n", f->name, f->minnctapersm, r ? "done" : *err);
        px_ra_nomincta = 0;
    }
    return r;
}

/* the loads and stores of local memory in o (spills and the PTX's own .local variables) */
static int px_nlocal(const struct px_mfunc *o)
{
    int i, n = 0;
    for (i = 0; i < o->ni; i++)
        n += !strncmp(o->i[i].text, "LDL", 3) || !strncmp(o->i[i].text, "STL", 3);
    return n;
}

static int px_compile1d(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err);

static int px_compile1b(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err)
{
    int r;
    px_isel_forcesv = px_cc_forcesv;
    r = px_compile1d(m, f, out, err);
    px_isel_forcesv = -1; /* (the order the one-block-more loop may have taken: for this making only) */
    return r;
}

/* the blocks of thr threads (a multiple of 64) that fit at once with nregs registers a thread, as px_compile1d counts them */
static long px_blocks(long thr, int nregs)
{
    return thr > 0 && nregs > 0 ? 65536 / (thr * ((nregs + 2 + 7) / 8 * 8)) : 0;
}

/* the blocks of thr threads that run at once on an SM by registers and by threads (1536 on sm_120) */
static long px_occ(long thr, int nregs)
{
    long b = px_blocks(thr, nregs), t = thr > 0 ? 1536 / thr : 0;
    return b < t ? b : t;
}

static int px_compile1d(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err)
{
    static char errbuf[400];
    int nls3 = -1, nreg3 = 0;
    long thr3 = 0;
    struct px_mfunc *o;
    int j, n = 0, pre, *pos, *labpos, ok = 0, reach = 0, raok, noweb = 0, *nx = 0, sm8x = SASS_SM8X, q;
    char line[PX_MTEXT + 80], (*xl)[PX_XLINE] = 0;
    memset(out, 0, sizeof *out);
    /* (selection and registers in sm_120's instructions with its tables, whatever the target: px_sm8x.c makes
       them the target's below) */
    sass_tab(120);
    ss_tab(120);
    if (!f->entry) {
        *err = "not a kernel";
        return 0;
    }
    /* (PX_ONLY=text, PX_SKIP=text: only the kernels whose name has the text, or all but those - the others
       are refused, and the driver's code runs for them: to see which kernel a time belongs to) */
    if ((getenv("PX_ONLY") && !strstr(f->name, getenv("PX_ONLY"))) || (getenv("PX_SKIP") && strstr(f->name, getenv("PX_SKIP")))) {
        *err = "left out (PX_ONLY, PX_SKIP)";
        return 0;
    }
    px_isel_nopweb = 0;
    px_isel_noweb = 0;
    px_isel_noldhoist = 0;
    px_isel_nols = px_cc_force3;
    px_isel_lsrmax = 0;
    px_isel_loopm0 = 1;
    px_isel_lscut = 0;
    if (px_isel_schedv(f) == 4 && !px_cc_force3 && f->maxntid[0] && !getenv("PX_LS_NOOCC")) {
        /* (the list scheduler keeps more alive than the order of PX_SCHEDV=3, up to the limit: fp8 dconv mxf8 at
           128 threads went from 140 registers to 252, three blocks at once to two. That order is made first and
           the scheduler held to the registers that let as many blocks run as with it. PX_LS_NOOCC) */
        long thr = (long)f->maxntid[0] * (f->maxntid[1] ? f->maxntid[1] : 1) * (f->maxntid[2] ? f->maxntid[2] : 1), nb;
        thr = (thr + 63) / 64 * 64; /* (as reg_limit counts them) */
        px_isel_nols = 1;
        p3_drop();
        p3.f = f;
        p3_flags(p3.fl);
        if ((o = px_isel(m, f, err)) != 0) {
            const int ok3 = px_ra(o, err);
            if (ok3 && o->nregs > 0) {
                nls3 = px_nlocal(o);
                nreg3 = o->nregs, thr3 = thr;
                nb = 65536 / (thr * ((o->nregs + 2 + 7) / 8 * 8));
                if (nb > 0)
                    px_isel_lsrmax = (int)(65536 / (thr * nb) / 8 * 8 - 2);
                if (getenv("PX_LSLOG"))
                    fprintf(stderr, "px: %s: order 3 %d registers, %ld blocks: at most %d\n", f->name, o->nregs, nb, px_isel_lsrmax);
            }
            if (p3_keep && ok3) {
                p3.o = o;
                p3.lsused = px_isel_lsused;
            } else
                px_mfree(o);
        }
        if (!p3.o)
            p3.f = 0;
        px_isel_nols = 0;
    }
    {
        int fl[P3_NFL];
        p3_flags(fl);
        if (px_cc_force3 && p3.o && p3.f == f && !memcmp(fl, p3.fl, sizeof fl)) {
            o = p3.o;
            p3.o = 0;
            p3.f = 0;
            px_isel_lsused = p3.lsused;
            raok = 1;
        } else {
            if (!(o = px_isel(m, f, err)))
                return 0;
            raok = px_ra(o, err);
        }
    }
    if (raok && px_isel_lsused && px_nlocal(o) > 8 && !getenv("PX_LS_LOOPM") && !getenv("PX_LS_MARGIN") && !getenv("PX_LOOPMGUARD_OFF")) {
        /* (the list order without its margin in loops (2e525cf) spills where the registers were already short: in
           nwc's corpus 55 modules gained local accesses, from 7 to 131 in two 864-product kernels. Where this
           order has more than 8, it is made again with the margin, and that one is taken if it has more than 8
           fewer. PX_LOOPMGUARD_OFF) */
        struct px_mfunc *o2;
        const char *e2 = 0;
        int n0 = px_nlocal(o);
        px_isel_loopm0 = 0;
        o2 = px_isel(m, f, &e2);
        if (o2 && px_ra(o2, &e2) && px_nlocal(o2) + 8 < n0) {
            if (getenv("PX_LSLOG")) fprintf(stderr, "px: %s: no loop margin spills (%d local accesses, with it %d): the margin\n", f->name, n0, px_nlocal(o2));
            px_mfree(o);
            o = o2;
        } else {
            if (o2) px_mfree(o2);
            px_isel_loopm0 = 1;
        }
    }
    if (!raok && getenv("PX_RETRYLOG"))
        fprintf(stderr, "px: %s: first try: %s\n", f->name, *err ? *err : "?");
    if (!raok && perf_remark_on())
        perf_remark(f->name, "sass-ra-retry", -1, 0,
                    "the first try did not fit in the registers (%.200s): what follows gives up the list order for the PTX "
                    "order%s, then the hoisted loads, kept conditions and guarded stretches, one by one, until one fits; "
                    "fix: %s", *err ? *err : "?", px_isel_lsused ? " (the list scheduler was used)" : "",
                    *err && strstr(*err, "predicate") ? "fewer conditions alive at once: bounds tests taken out of the "
                    "unrolled body or made one (a tile that is all in or all out), fewer unrolled guarded stretches"
                    : "fewer values alive at once per thread: a smaller tile per thread, less unrolling, or loads issued "
                    "nearer their use");
    if (raok && px_isel_lsused && nls3 >= 0 && nreg3 > 0 && !getenv("PX_LS_NOSTEP") &&
        (px_nlocal(o) > nls3 || (getenv("PX_LS_STEPOCC") && px_blocks(thr3, o->nregs) < px_blocks(thr3, nreg3)))) {
        /* (the list order spills where order 3 did not, or runs fewer blocks at once: made again with its limit
           lower by 16 registers at a time, down to half order 3's count, and the first that fits as order 3 does -
           no more frame accesses, as many blocks - is the list order; px_compile1's weighing then picks between
           it and order 3 as before. The scheduler fills its stretches up to the limit, and the allocation needs
           more than it counted: nwc's fp8 attention backward reached 251 of 253 in its 502-instruction stretch
           and spilled 24, so the whole order went back to order 3 (PX_LS_MARGIN=40 alone: 48.6 -> 44.0 ms on an
           RTX 5060 Ti); the pv-split forward, 136 registers for 126, ran one block where order 3 ran two.
           Only where it spilled: where it ran fewer blocks (PX_LS_STEPOCC=1: there too), the squeezed order won
           px_compile1's weighing and lost on the device - M3's 13829x6912x480 GEMM, 164 registers for 3 blocks,
           2.37 -> 2.62 ms on an RTX 5060 Ti. And only in no more of the register file than order 3 took (in 8s,
           as allocated; PX_LS_STEPGROW: more too): winding's bf16 attention backward, order 3 196 of 254 at one
           block, took the stepped list order at 252, px_compile1's weighing 13% fewer stalls, and ran 2% slower
           (27.5 -> 28.1 ms); every stepped order that won on the device - convs 6-42% faster, winding's GEMM 36% -
           was at order 3's count or under. And the first try that fits ends the stepping, taken or not (PX_LS_STEPON:
           lower still until one is in order 3's count): stepped further, M3's fp8 attention backward came to 26.4 ms
           against order 3's 24.6. PX_LS_NOSTEP: not; PX_LSLOG: the tries) */
        int cut, lo = nreg3;
        for (cut = 16; px_ra_limit(f) - cut >= lo / 2 && cut <= 160; cut += 16) {
            struct px_mfunc *o2;
            const char *e2 = 0;
            int ok2;
            px_isel_lscut = cut;
            if (px_isel_lsrmax > 0 && px_isel_lsrmax - cut < lo / 2)
                break;
            o2 = px_isel(m, f, &e2);
            if (!o2)
                break;
            ok2 = px_ra(o2, &e2) && px_isel_lsused;
            if (getenv("PX_LSLOG"))
                fprintf(stderr, "px: %s: list order %d below its limit: %s, %d registers, %d local accesses\n", f->name, cut,
                        ok2 ? "fits" : "does not fit", ok2 ? o2->nregs : 0, ok2 ? px_nlocal(o2) : 0);
            if (ok2 && px_nlocal(o2) <= nls3 && px_blocks(thr3, o2->nregs) >= px_blocks(thr3, nreg3) &&
                (getenv("PX_LS_STEPGROW") || (o2->nregs + 2 + 7) / 8 <= (nreg3 + 2 + 7) / 8)) {
                px_mfree(o);
                o = o2;
                break;
            }
            ok2 = ok2 && px_nlocal(o2) <= nls3;
            px_mfree(o2);
            if (ok2 && !getenv("PX_LS_STEPON"))
                break;
        }
        /* (the limit back for whatever is made after: order 3's stretches that use the list scheduler, px_compile1's
           order 3, the retries; left lower, it changed kernels whose list order was not taken - two of M3's GEMMs 6-11%
           slower) */
        px_isel_lscut = 0;
    }
    if (raok && px_isel_lsused && nls3 >= 0 && px_nlocal(o) > nls3 && perf_remark_on())
        perf_remark(f->name, "sass-list-order-spills", -1, 0,
                    "the list scheduler's order fits only with %d loads and stores of local memory (the PTX order: %d)%s; "
                    "fix: fewer values alive at once per thread", px_nlocal(o), nls3,
                    !getenv("PX_LS_SPILLOK") ? ": the PTX order is used (PX_LS_SPILLOK: not)" : "");
    if (raok && px_isel_lsused && nls3 >= 0 && px_nlocal(o) > nls3 && !getenv("PX_LS_SPILLOK")) {
        /* (the scheduler's order is given up where it fits only with more frame accesses than order 3 had. The
           winding model's attention backward kernel: 18 spills at 252 registers in it, none at 196 in order 3,
           whose higher stall sum lost px_compile1's pick - 119.9 ms for 115.6 (ptxas 98.7); on an RTX PRO 4500,
           ms in kernels: winding train 2976 -> 2938, infer 1073 -> 1058, dinovol train 915 -> 907, ultra train,
           dinovol and lasagna infer the same. It was off by default for the C=32 bf16 conv, 36 spills there and
           9% faster than in order 3. PX_LS_SPILLOK: keep the scheduler's order) */
        if (getenv("PX_LSLOG"))
            fprintf(stderr, "px: %s: the list order spills (%d local accesses, order 3 %d): order 3\n", f->name, px_nlocal(o), nls3);
        raok = 0;
    }
    if (!raok && !px_isel_safe && px_isel_lsused) {
        /* (the list scheduler's order did not fit: the stretches in the order of PX_SCHEDV=3 before anything else
           is given up - fp8 dconv-wgrad at 288 threads, 2 blocks went without .minnctapersm at 146 registers,
           half as many blocks and 1.5 times the time. px_isel_nols stays for whatever else is tried) */
        px_mfree(o);
        px_isel_nols = 1;
        if (!(o = px_isel(m, f, err)))
            return 0;
        raok = px_ra(o, err);
    }
    if (!raok && !px_isel_safe && !getenv("PX_NOHOISTRETRY")) {
        /* (global loads hoisted ahead hold their registers longer: nwc's direct conv forward kernel loads its
           eight A fragments of four ahead of the products, 144 alive for 126, and the next tries took the
           packs away - 4240 copies, 37% slower than ptxas. First without the hoisting; px_isel_noldhoist
           stays for whatever else is tried for this kernel. PX_NOHOISTRETRY) */
        px_mfree(o);
        px_isel_noldhoist = 1;
        if (!(o = px_isel(m, f, err)))
            return 0;
        raok = px_ra(o, err);
    }
    if (!raok && !px_isel_safe && px_pweb_on()) {
        /* (conditions that are kept and not made again are predicates alive longer, and there are seven:
           first without that - px_isel_nopweb stays for whatever else is tried for this kernel) */
        px_mfree(o);
        px_isel_nopweb = 1;
        if (!(o = px_isel(m, f, err)))
            return 0;
        raok = px_ra(o, err);
    }
    if (!raok && !px_isel_safe) {
        /* (what puts stretches under guards keeps predicates alive longer, and there are seven: without it) */
        px_mfree(o);
        px_isel_safe = 1;
        o = px_isel(m, f, err);
        if (o && !px_ra(o, err)) {
            int again = o->npack > 0;
            px_mfree(o);
            o = 0;
            if (again) {
                px_isel_nopack = 1;
                o = px_isel(m, f, err);
                px_isel_nopack = 0;
                if (o && !px_ra(o, err)) {
                    px_mfree(o);
                    o = 0;
                }
            }
        }
        px_isel_safe = 0;
        if (!o)
            return 0;
    } else if (0) {
        int again = o->npack > 0;
        px_mfree(o);
        if (!again)
            return 0;
        px_isel_nopack = 1;
        o = px_isel(m, f, err);
        px_isel_nopack = 0;
        if (!o)
            return 0;
        if (!px_ra(o, err)) {
            px_mfree(o);
            return 0;
        }
    }
    /* The order of a straight line again with a longer look ahead (16 for 3): the instructions that wait for
       each other stand further apart, and more registers are alive at once. Kept when the frame gets no more
       loads and stores by it, a thirty-second at most - the stem wgrad kernel has the same either way and is
       3% faster (6.01 to 5.83 ms), the fp4 one has 219 for 148 and would be 6% slower. PX_NOWIDE: not tried;
       PX_SCHEDVW=n: that look ahead and no other. */
    if (!px_isel_safe && !getenv("PX_NOWIDE") && !getenv("PX_SCHEDVW") && !getenv("PX_NOSCHEDV") && !px_fast()) {
        struct px_mfunc *o2;
        const char *e2 = 0;
        int f1 = 0, f2 = 0;
        px_isel_reach = 16;
        o2 = px_isel(m, f, &e2);
        px_isel_reach = 0;
        if (o2 && px_ra(o2, &e2)) {
            for (j = 0; j < o->ni; j++)
                f1 += !strncmp(o->i[j].text, "LDL", 3) || !strncmp(o->i[j].text, "STL", 3);
            for (j = 0; j < o2->ni; j++)
                f2 += !strncmp(o2->i[j].text, "LDL", 3) || !strncmp(o2->i[j].text, "STL", 3);
            if (f2 <= f1 + f1 / 32) {
                px_mfree(o);
                o = o2;
                o2 = 0;
                reach = 16;
            }
        }
        if (o2)
            px_mfree(o2);
    }
    /* With fewer registers: the multiprocessor's 65536 are shared out among the threads it runs at once, by
       the count the cubin states in eights, and the allocator takes a new register while there is one - ufsm's
       loss kernel named 88 where ptxas has 54, and so many fewer threads ran at once: 7.2 ms for 5.7 with 68.
       How many whole blocks fit is what counts: that kernel's time is the same with 90 and with 120 stated
       (PX_REGPAD), 5.5 ms with 76 and 4.7 with 64. The limit goes down by eight while the kernel does without
       the frame and gets no more than a twenty-fifth more instructions (what waits in a uniform register
       or is made again where it is read; PX_TIGHTN: so many). Not for a kernel that reads and writes the
       frame: the kron kernel, 56 such, is a fifth slower with a fourth block on the multiprocessor (940 ms
       for 792, the same code with 66 registers stated and with 58). PX_NOTIGHT: the first count; not after
       PX_MAXREG or PX_REGLIM; PX_TIGHTLOG. */
    /* (PX_FAST - nwc's every compile - left a small kernel with the registers of its first try: papyrus' mx4 store, 343
       instructions, 80 registers for 64 so, ptxas 40. A kernel of at most PX_FASTTIGHT instructions (1500) is held to
       fewer as without it; the tries of a kernel that size cost milliseconds) */
    if (!(!getenv("PX_NOLSFP8") && px_isel_fp8mma(f)) && !getenv("PX_NOTIGHT") && !getenv("PX_MAXREG") && !getenv("PX_REGLIM") && (!px_fast() || o->ni <= px_fasttight())) {
        int f1 = 0, l1 = 0, lim, n1 = o->ni, own = 0;
        for (j = 0; j < o->ni; j++) {
            f1 += !strncmp(o->i[j].text, "LDL", 3) || !strncmp(o->i[j].text, "STL", 3);
            l1 += !strncmp(o->i[j].text, "LDL", 3);
        }
        /* A kernel that keeps registers in the frame: eight fewer while it has no more than a tenth more
           loads from the frame than at first (the stores are not waited for). The stem wgrad kernel has 225
           with 110 registers, 243 with 94 and 316 with 86: 6.0 ms, 4.9 and 5.2 - ptxas states 96 for it and
           for 18 more of its kind, where the directives allow 112; the head's backward kernel has 14 with
           124 and 33 with 100 and is 15% slower so. Not a kernel with local variables of its own (.local):
           that is the kron kernel above, whose frame is its array. PX_NOTIGHTF: only kernels without. */
        for (j = 0; j < f->nst; j++)
            own |= f->st[j].kind == PX_S_DECL && !strncmp(f->st[j].name, ".local", 6);
        /* (nor one of more than 20000 instructions, PX_TIGHTMAX: ufsm's largest, 70000, take 23 s to make
           once, and all 81 kernels of bench_f4conv 212 s for 155) */
        if (getenv("PX_NOTIGHTF") || o->ni > (getenv("PX_TIGHTMAX") ? atoi(getenv("PX_TIGHTMAX")) : 20000))
            own = 1;
        for (lim = ((o->nregs < 2 ? 2 : o->nregs) + 2 + 7) / 8 * 8 - 8; lim >= 24 && (!f1 || !own); lim -= 8) {
            struct px_mfunc *o2 = 0;
            const char *e2 = 0;
            int f2 = 0, l2 = 0, tr;
            /* (with the look ahead the kernel was made with, and where that does not do for a kernel that
               keeps registers in the frame, with the other one: the stem kernel has 273 frame operations
               for 238 with 102 registers with the long one and 239 with the short; bench_head's forward
               kernel 101 for 17 with 68 registers with the short one and 22 with the long. A kernel
               without the frame keeps its order: bench_attn's forward kernel with 172 registers for 188
               in the short order is 12% slower, 37.5 ms for 33.6) */
            for (tr = 0; tr < (f1 && !getenv("PX_NOWIDE") && !getenv("PX_SCHEDVW") && !getenv("PX_NOSCHEDV") ? 2 : 1) && !o2; tr++) {
                px_ra_maxreg = lim - 2;
                px_isel_reach = tr ? (reach ? 0 : 16) : reach;
                o2 = px_isel(m, f, &e2);
                px_isel_reach = 0;
                if (o2 && !px_ra(o2, &e2)) {
                    px_mfree(o2);
                    o2 = 0;
                }
                px_ra_maxreg = 0;
                if (!o2)
                    continue;
                f2 = l2 = 0;
                for (j = 0; j < o2->ni; j++) {
                    f2 += !strncmp(o2->i[j].text, "LDL", 3) || !strncmp(o2->i[j].text, "STL", 3);
                    l2 += !strncmp(o2->i[j].text, "LDL", 3);
                }
                if (getenv("PX_TIGHTLOG"))
                    fprintf(stderr, "tight: %s: limit %d: %d registers, %d instructions (%d), frame %d (%d)\n", f->name, lim, o2->nregs, o2->ni, n1, f2, f1);
                if ((f1 ? l2 > l1 + l1 / 10 : f2 > 0) || o2->ni > n1 + (getenv("PX_TIGHTN") ? atoi(getenv("PX_TIGHTN")) : n1 / 25)) {
                    px_mfree(o2);
                    o2 = 0;
                } else if (tr)
                    reach = reach ? 0 : 16;
            }
            if (!o2)
                break;
            px_mfree(o);
            o = o2;
        }
    }
    /* One block more on the multiprocessor. A block's warps, counted in twos, times the count stated, taken
       in eights, is what a block has of the 65536: bench_head's forward kernel, 256 threads, is 8.0 ms with
       65 to 80 stated - three blocks - and 9.7 with 81 to 106, two; the fp4 wgrad kernel, 288 threads, 1.61 ms
       with 90 to 96 and 2.13 with 97. Where .maxntid says how many threads a block has, the kernel is made
       with the most registers that let one block more run, while it gets no more than a sixteenth more
       instructions and, for every 64 it has, one more load from the frame - in the order it has
       (PX_TIGHTB2: with the other look ahead too - "up2 fwd" is 6.1 ms so for 4.7). A kernel whose shared
       memory is given at the launch (.extern .shared) may not have room for the block: no load more
       there (PX_TIGHTBX: as the others - bench_s2b's and bench_s2f's kernels are 3 to 6% slower so, fstem
       up fwd 8%); one that declares it all, only while the blocks' memory fits 101376 bytes. And no further than 768 threads at once (PX_TIGHTTHR): 1024, four blocks of 256, are no faster than three
       (the forward kernel 8.3 ms with 64 stated; the kron kernel a fifth slower). PX_NOTIGHTB; not after
       PX_NOTIGHT, PX_MAXREG or PX_REGLIM, nor a kernel of more than PX_TIGHTMAX instructions. */
    while (!px_cc_notb && (!px_fast() || o->ni <= px_fasttight()) && !(!getenv("PX_NOLSFP8") && px_isel_fp8mma(f)) && !getenv("PX_NOTIGHT") && !getenv("PX_NOTIGHTB") && !getenv("PX_MAXREG") && !getenv("PX_REGLIM") && f->maxntid[0] &&
           o->ni <= (getenv("PX_TIGHTMAX") ? atoi(getenv("PX_TIGHTMAX")) : 20000)) {
        long thr = 1, w, b, lim, smem = 0;
        int n1 = o->ni, l1 = 0, tr, l2 = 0, smext = 0, slack, tbn, tls;
        struct px_mfunc *o2 = 0;
        /* (the shared memory a block has, where the module says: all it uses is declared with its size) */
        for (j = 0; j < m->nvar; j++)
            if (m->var[j].space && strstr(m->var[j].space, "shared") && px_shared_used(m, f, &m->var[j])) {
                const char *t = m->var[j].type ? m->var[j].type : "";
                if (strstr(m->var[j].space, "extern"))
                    smext = 1;
                smem += (long)(m->var[j].count ? m->var[j].count : 1) * (strstr(t, "64") ? 8 : strstr(t, "32") ? 4 : strstr(t, "16") ? 2 : 1);
            }
        for (j = 0; j < 3; j++)
            if (f->maxntid[j])
                thr *= (long)f->maxntid[j];
        w = (thr + 63) / 64 * 2;
        b = 65536 / (w * 32 * (((o->nregs < 2 ? 2 : o->nregs) + 2 + 7) / 8 * 8));
        for (j = 0; j < o->ni; j++)
            l1 += !strncmp(o->i[j].text, "LDL", 3);
        /* (768 threads for a kernel that reads the frame, the kron kernel's kind; 1536 for one that does not: the
           winding model's mx4/fp8 stores and maps, grid-stride loops of 256 threads held to 76 registers, three
           blocks, got 4 to 6 - store-mx4 11.4 ms -> 9.6 (ptxas 7.5, 40 registers), the train step's kernels 2495 ms
           -> 2459 on an RTX PRO 4500) */
        if (b < 1 || (b + 1) * thr > (getenv("PX_TIGHTTHR") ? atol(getenv("PX_TIGHTTHR")) : l1 ? 768 : 1536))
            break;
        if (!smext && (b + 1) * smem > 101376)
            break;
        /* (a load from the frame per 40 instructions for the block more: it was per 128 - mega2's mx4/fp8 stores, 256 threads,
           62 registers and four blocks where ptxas has 40 and six; with 40 they get five. RTX 5060 Ti, ms in kernels over 3
           steps: mega2 Q3 train 1833 -> 1798, ufsm_tiny train 181.5 -> 179.6, mega2 a4, winding infer and train, ultra train
           and lasagna train the same within 0.2%. PX_TIGHTBL=n) */
        slack = smext && !getenv("PX_TIGHTBX") ? 0 : n1 / (getenv("PX_TIGHTBL") && atoi(getenv("PX_TIGHTBL")) > 0 ? atoi(getenv("PX_TIGHTBL")) : 40);
        lim = 65536 / (w * 32 * (b + 1)) / 8 * 8;
        if (lim < 24)
            break;
        /* (a block more for up to an eighth more instructions, PX_TIGHTBN=n: n1/n. It was a sixteenth: ultra's
           mx4/fp8 stores and maps and its small GEMMs' finishing kernels stayed a block short for the constants made
           again where they are read; RTX PRO 4500, ms in kernels: ultra infer 89.2 -> 86.4, train 220.8 -> 217.1,
           ufsm_tiny train 181.9 -> 180.3, dinovol_vit train 1309 -> 1301, ink3d infer and lasagna train the same) */
        tbn = getenv("PX_TIGHTBN") && atoi(getenv("PX_TIGHTBN")) > 0 ? atoi(getenv("PX_TIGHTBN")) : 8;
        /* (and without a register for every value, cl_web, where that is what takes the registers: ufsm's
           stride-2 backward kernel is made with 76 so and 80 with, three blocks or two, 3.47 ms or 4.22.
           PX_NOWEBTRY) */
        for (tr = 0; tr < (getenv("PX_TIGHTB2") && !getenv("PX_NOWIDE") && !getenv("PX_SCHEDVW") && !getenv("PX_NOSCHEDV") ? 4 : 2) && !o2; tr++) {
            const char *e2 = 0;
            if ((tr & 1) && (getenv("PX_NOWEBTRY") || getenv("PX_NOWEB") || px_isel_safe))
                continue;
            px_ra_maxreg = (int)lim - 2;
            px_isel_reach = tr & 2 ? (reach ? 0 : 16) : reach;
            px_isel_noweb = tr & 1 ? !noweb : noweb;
            o2 = px_isel(m, f, &e2);
            px_isel_reach = 0;
            px_isel_noweb = noweb;
            if (o2 && !px_ra(o2, &e2)) {
                px_mfree(o2);
                o2 = 0;
            }
            px_ra_maxreg = 0;
            if (!o2)
                continue;
            l2 = 0;
            for (j = 0; j < o2->ni; j++)
                l2 += !strncmp(o2->i[j].text, "LDL", 3);
            if (getenv("PX_TIGHTLOG"))
                fprintf(stderr, "tight: %s: %ld blocks with limit %ld: %d registers, %d instructions (%d), loads %d (%d)\n", f->name, b + 1, lim, o2->nregs, o2->ni, n1, l2, l1);
            if (o2->ni > n1 + n1 / tbn || l2 > l1 + slack) {
                px_mfree(o2);
                o2 = 0;
            } else {
                if (tr & 2)
                    reach = reach ? 0 : 16;
                if (tr & 1)
                    noweb = !noweb;
            }
        }
        for (j = 0, tls = !getenv("PX_NOTIGHTLS"); j < o->ni && tls && !getenv("PX_TIGHTLSMMA"); j++)
            if (strstr(o->i[j].text, "MMA"))
                tls = 0;
        if (!o2 && px_isel_forcesv < 0 && tls) {
            /* (in the list scheduler's order held to the block more's registers, before the PTX's order: recon's FFT row
               pass, 512 threads, order 3 at 82 registers and one block, went to the PTX's order at 62 for two - its
               butterflies' multiplies and adds each waiting for the one before, 129 FP instructions at stall 4 where
               ptxas, 64 registers and two blocks, has 9: 32.6 us a call against ptxas's 23.0 on an RTX 5060 Ti.
               Not in a kernel of MMAs (PX_TIGHTLSMMA: there too): timesformer's 13312x512x2048 dgrad GEMM took it and went
               0.7 -> 1.4 ms, the train step's kernels 567 -> 600 ms. PX_NOTIGHTLS; PX_TIGHTLSM=n: the scheduler's margin, 8) */
            const char *e2 = 0;
            const int svr = px_isel_lsrmax, svc = px_isel_lscut, svn = px_isel_nols;
            px_ra_maxreg = (int)lim - 2;
            px_isel_forcesv = 4;
            px_isel_nols = 0;
            px_isel_lsrmax = (int)lim - 2 + 16 - (getenv("PX_TIGHTLSM") ? atoi(getenv("PX_TIGHTLSM")) : 8);
            px_isel_lscut = 0;
            o2 = px_isel(m, f, &e2);
            if (o2 && !px_ra(o2, &e2)) {
                px_mfree(o2);
                o2 = 0;
            }
            px_ra_maxreg = 0;
            px_isel_lsrmax = svr, px_isel_lscut = svc, px_isel_nols = svn;
            if (o2) {
                l2 = 0;
                for (j = 0; j < o2->ni; j++)
                    l2 += !strncmp(o2->i[j].text, "LDL", 3);
                if (getenv("PX_TIGHTLOG"))
                    fprintf(stderr, "tight: %s: %ld blocks with limit %ld in the list order: %d registers, %d instructions (%d), loads %d (%d)\n", f->name, b + 1, lim, o2->nregs, o2->ni, n1, l2, l1);
                /* (a load from the frame per 40 instructions here too where the block's shared memory is given at the
                   launch: the PTX's order, the other way to the block more, is no surer of its room) */
                if (o2->ni > n1 + n1 / tbn || l2 > l1 + n1 / (getenv("PX_TIGHTLSL") ? atoi(getenv("PX_TIGHTLSL")) : 40)) {
                    px_mfree(o2);
                    o2 = 0;
                }
            }
            if (!o2)
                px_isel_forcesv = -1;
        }
        if (!o2 && px_isel_forcesv < 0 && px_isel_schedv(f) != 0 && !getenv("PX_NOTIGHTSV0")) {
            /* (in the PTX's order, PX_SCHEDV=0, where the scheduler's would not fit: the loads it moves up all
               alive at once - winding's map kernels, 256 threads, 80 registers in order 3 where ptxas has 40,
               three blocks for six; 40 in the PTX's order with 4% more instructions. Kept for the rest of the
               tries. PX_NOTIGHTSV0) */
            const char *e2 = 0;
            px_ra_maxreg = (int)lim - 2;
            px_isel_forcesv = 0;
            o2 = px_isel(m, f, &e2);
            if (o2 && !px_ra(o2, &e2)) {
                px_mfree(o2);
                o2 = 0;
            }
            px_ra_maxreg = 0;
            if (o2) {
                l2 = 0;
                for (j = 0; j < o2->ni; j++)
                    l2 += !strncmp(o2->i[j].text, "LDL", 3);
                if (getenv("PX_TIGHTLOG"))
                    fprintf(stderr, "tight: %s: %ld blocks with limit %ld in the PTX's order: %d registers, %d instructions (%d), loads %d (%d)\n", f->name, b + 1, lim, o2->nregs, o2->ni, n1, l2, l1);
                if (o2->ni > n1 + n1 / tbn || l2 > l1 + slack) {
                    px_mfree(o2);
                    o2 = 0;
                }
            }
            if (!o2)
                px_isel_forcesv = -1;
        }
        if (!o2)
            break;
        px_mfree(o);
        o = o2;
    }
    /* The block's index, S2R SR_CTAID.x, is uniform and is read again in front of each of its readers if it
       has no register left (ra_remat) - or it is kept, in a uniform register if there is one: what has fewer
       loads from the frame of the two. ufsm's fp4 wgrad kernel has 78 so for 91 and is 116 ms for 129
       (bench_wgl0, ptxas 60); its forward kernels, with all uniform registers taken, have 20 to 170 more.
       PX_NOS2RTRY; not after PX_REMATS2R. */
    cc_ldl = cc_s2r = 0;
    for (j = 0; j < o->ni; j++)
        cc_ldl += !strncmp(o->i[j].text, "LDL", 3), cc_s2r += !strncmp(o->i[j].text, "S2R", 3) && strstr(o->i[j].text, "SR_CTAID") != 0;
    {
        /* (how often the frame is read and written as the loops have it: a branch back to a label makes the
           places between one loop deeper) */
        int *lp = (int *)malloc((size_t)(o->nlab + 1) * sizeof(int)), *dd = (int *)calloc((size_t)o->ni + 2, sizeof(int)), d = 0, q;
        for (j = 0; j < o->nlab; j++)
            lp[j] = -1;
        for (j = 0; j < o->ni; j++)
            if (o->i[j].label >= 0 && o->i[j].label < o->nlab)
                lp[o->i[j].label] = j;
        for (j = 0; j < o->ni; j++)
            if (o->i[j].target >= 0 && o->i[j].target < o->nlab && lp[o->i[j].target] >= 0 && lp[o->i[j].target] <= j && strncmp(o->i[j].text, "BSSY", 4)) {
                dd[lp[o->i[j].target]]++;
                dd[j + 1]--;
            }
        cc_wfr = 0;
        for (j = 0; j < o->ni; j++) {
            double wt = 1;
            d += dd[j];
            for (q = 0; q < d && q < 4; q++)
                wt *= 8;
            if (!strncmp(o->i[j].text, "LDL", 3) || !strncmp(o->i[j].text, "STL", 3)) {
                /* (a store of what a load from global memory wrote a few instructions before waits for that
                   load, some 500 cycles where a load from the frame or a store of a register long written
                   takes a few: 16 times. PX_WFRLD=n: n times) */
                int b2, ldw = getenv("PX_WFRLD") ? atoi(getenv("PX_WFRLD")) : 16, st = !strncmp(o->i[j].text, "STL", 3) && o->i[j].nop >= 1;
                double m = 1;
                for (b2 = j - 1; st && b2 >= 0 && b2 >= j - 8 && o->i[b2].label < 0 && o->i[b2].target < 0; b2--) {
                    int k2, wr = 0;
                    for (k2 = 0; k2 < o->i[b2].nop; k2++)
                        if (o->i[b2].op[k2].def && o->i[b2].op[k2].v == o->i[j].op[0].v)
                            wr = 1;
                    if (wr) {
                        if (!strncmp(o->i[b2].text, "LDG", 3) || !strncmp(o->i[b2].text, "LD.", 3))
                            m = ldw;
                        break;
                    }
                }
                cc_wfr += wt * m;
            }
        }
        free(lp);
        free(dd);
    }
    pre = 1 + (o->frame != 0) + (o->uses_desc != 0) + o->nselur;
    out->frame = o->frame;
    sass_tab(sass_sm);
    ss_tab(sass_sm);
    if (sm8x || SASS_SM10X) {
        /* the target's instructions for each: nx[j] of them, from xl[PX_XMAX * j]; sm_10x: only for what its
           table does not take as it is (a branch, which names a label yet, is taken as it is) */
        char why[160];
        struct sass_insn tr;
        const char *terr;
        nx = (int *)calloc((size_t)o->ni + 1, sizeof *nx);
        xl = (char (*)[PX_XLINE])malloc(((size_t)o->ni + 1) * PX_XMAX * sizeof *xl);
        for (j = 0; j < o->ni; j++) {
            if (!o->i[j].text[0])
                continue;
            px_mprint_phys(o, &o->i[j], line);
            if (!sm8x && (o->i[j].target >= 0 || px_asm(line, 0, &tr, &terr))) {
                strcpy(xl[(size_t)PX_XMAX * j], line);
                nx[j] = 1;
                continue;
            }
            if ((nx[j] = px_sm8x(line, xl + (size_t)PX_XMAX * j, why)) < 0) {
                sprintf(errbuf, "%.100s: %.250s", f->name, why);
                *err = errbuf;
                free(nx);
                free(xl);
                px_mfree(o);
                return 0;
            }
        }
    }
    pos = (int *)malloc((size_t)(o->ni + 1) * sizeof *pos);
    labpos = (int *)malloc((size_t)(o->nlab + 1) * sizeof *labpos);
    for (j = 0; j < o->nlab; j++)
        labpos[j] = -1;
    for (j = 0; j < o->ni; j++) {
        pos[j] = pre + n;
        if (o->i[j].label >= 0)
            labpos[o->i[j].label] = pre + n;
        n += nx ? nx[j] : o->i[j].text[0] != 0;
    }
    out->n = pre + n;
    out->nregs = o->nregs < 2 ? 2 : o->nregs;
    /* (PX_REGPAD=n: n more registers stated than are named - to measure what the count alone does to the
       number of threads that run at once) */
    if (getenv("PX_REGPAD") && out->nregs + atoi(getenv("PX_REGPAD")) <= 253)
        out->nregs += atoi(getenv("PX_REGPAD"));
    out->in = (struct sass_insn *)calloc((size_t)out->n, sizeof *out->in);
    out->tgt = (int *)malloc((size_t)out->n * sizeof *out->tgt);
    for (j = 0; j < out->n; j++)
        out->tgt[j] = -1;
    /* (the stack pointer, the frame below it, the descriptor of global memory: sm_8x's places in bank 0) */
    if (!px_asm(sm8x ? "MOV R1, c[0x0][0x28]" : "LDC R1, c[0x0][0x37c]", 0, &out->in[0], err))
        goto done;
    if (o->frame) {
        sprintf(line, sm8x ? "IADD3 R1, R1, -0x%lx, RZ" : SASS_SM10X ? "IADD3 R1, PT, PT, R1, -0x%lx, RZ" : "IADD R1, R1, -0x%lx", o->frame);
        if (!px_asm(line, 16, &out->in[1], err))
            goto done;
    }
    if (o->uses_desc && !px_asm(sm8x ? "ULDC.64 UR4, c[0x0][0x118]" : "LDCU.64 UR4, c[0x0][0x358]", 0, &out->in[pre - 1 - o->nselur], err))
        goto done;
    for (j = 0; j < o->nselur; j++) {
        sprintf(line, "UMOV UR%d, 0x%x", px_selur(j), (unsigned)o->selur[j]);
        if (!px_asm(line, 0, &out->in[pre - o->nselur + j], err))
            goto done;
    }
    for (j = 0; j < o->ni; j++) {
        const struct px_minsn *mi = &o->i[j];
        int k;
        if (!mi->text[0])
            continue;
        k = px_mprint_phys(o, mi, line);
        if (nx)
            strcpy(line, xl[(size_t)PX_XMAX * j]);
        /* (sm_8x: WARPSYNC.COLLECTIVE's became a WARPSYNC, which names no place) */
        if (mi->target >= 0 && !(sm8x && !strstr(line, ".L"))) {
            char *p = strrchr(line, '.');
            int t = mi->target < o->nlab ? labpos[mi->target] : -1;
            if (t < 0 || t >= out->n || !p || p[1] != 'L') {
                sprintf(errbuf, "%.100s: a branch to a label that is no instruction's place", f->name);
                *err = errbuf;
                goto done;
            }
            sprintf(p, "0x%x", (unsigned)t * 16);
            out->tgt[pos[j]] = t;
        }
        (void)k;
        if (!px_asm(line, (sass_u64)pos[j] * 16, &out->in[pos[j]], err)) {
            if (!getenv("PX_ASMALL_TMP")) goto done;
            fprintf(stderr, "ASMFAIL %s\n", line);
        }
        for (q = 1; nx && q < nx[j]; q++)
            if (!px_asm(xl[(size_t)PX_XMAX * j + q], (sass_u64)(pos[j] + q) * 16, &out->in[pos[j] + q], err)) {
                if (!getenv("PX_ASMALL_TMP")) goto done;
                fprintf(stderr, "ASMFAIL %s\n", xl[(size_t)PX_XMAX * j + q]);
            }
    }
    ok = 1;
done:
    free(nx);
    free(xl);
    free(pos);
    free(labpos);
    px_mfree(o);
    if (!ok)
        px_code_free(out);
    return ok;
}

/* The block's index, S2R SR_CTAID.x, is uniform and is read again in front of each of its readers if it has
   no register left (ra_remat) - or it is kept, in a uniform register if there is one: the kernel is made both
   ways if it loads from the frame, and it is kept where that costs no more than a thirty-second more such loads and no more registers. ufsm's fp4
   wgrad kernel has 78 so for 91 and is 116 ms for 129 (bench_wgl0, ptxas 60); its forward kernels, with all
   uniform registers taken, have 20 to 170 more and are 3 to 5% slower. PX_NOS2RTRY; not after PX_REMATS2R or
   PX_NOREMAT; PX_TIGHTLOG. */
static int px_compile2(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err)
{
    struct px_code o2;
    const char *e2 = 0;
    int r, l1, n1, r2;
    double w1;
    px_ra_s2r = 0;
    r = px_compile1(m, f, out, err);
    w1 = cc_wfr;
    if (!r || !cc_ldl || !cc_s2r || getenv("PX_NOS2RTRY") || getenv("PX_REMATS2R") || getenv("PX_NOREMAT") || px_fast())
        return r;
    l1 = cc_ldl, n1 = out->nregs;
    px_ra_s2r = 1;
    r2 = px_compile1(m, f, &o2, &e2);
    px_ra_s2r = 0;
    if (getenv("PX_TIGHTLOG"))
        fprintf(stderr, "s2r: %s: %d loads from the frame with the block's index kept, %d without (%d registers, %d)\n", f->name, r2 ? cc_ldl : -1, l1, r2 ? o2.nregs : -1, n1);
    /* (kept unless that costs loads: with a thirty-second more it is still the faster one - the wgrad kernel
       with 91 loads kept and 90 not is 116 ms kept and 130 not) */
    if (r2 && cc_ldl <= l1 + l1 / 32 && o2.nregs <= n1) {
        px_code_free(out);
        *out = o2;
        w1 = cc_wfr;
    } else if (r2)
        px_code_free(&o2);
    cc_wfr = w1;
    return r;
}

/* Region spilling (px_ra's ra_region) or not: the kernel is made both ways where it keeps registers in the
   frame, and what reads and writes the frame less often as its loops have it (cc_wfr) is kept, without more
   registers. ultra's forward conv kernels are 3 to 6% faster with it and some backward-data ones 15 to 20%
   slower, which the count of frame operations alone did not tell apart. PX_NOREGIONTRY: with it always;
   PX_NOREGION: never; PX_TIGHTLOG. */
static int px_compile0(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err)
{
    struct px_code o3;
    const char *e3 = 0;
    int r, r3, n1;
    double w1;
    px_ra_noregion = 0;
    r = px_compile2(m, f, out, err);
    if (!r || !out->frame || getenv("PX_NOREGIONTRY") || getenv("PX_NOREGION") || px_fast())
        return r;
    w1 = cc_wfr, n1 = out->nregs;
    px_ra_noregion = 1;
    r3 = px_compile2(m, f, &o3, &e3);
    px_ra_noregion = 0;
    if (getenv("PX_TIGHTLOG"))
        fprintf(stderr, "region: %s: frame operations as the loops run them %.0f with region spilling, %.0f without (%d registers, %d)\n", f->name, w1,
                r3 ? cc_wfr : -1.0, n1, r3 ? o3.nregs : -1);
    if (r3 && (cc_wfr <= w1 || o3.nregs < n1)) {
        px_code_free(out);
        *out = o3;
    } else if (r3)
        px_code_free(&o3);
    return r;
}

/* the remarks on a kernel's code as made: local memory, and the registers where a few fewer would let another
   block run (remark.h) */
static void px_remark_code(const struct px_func *f, const struct px_code *c)
{
    /* (made by mcc, not the run time: the run time's PX_FAST, a CUDA program's usual setting, may give other code) */
    const char *note = perf_remark_mcc() && !px_fast() ? " [mcc's own SASS with PX_FAST off: the run time's code (PX_FAST=1, as nwc runs) may differ]" : "";
    long thr = (long)f->maxntid[0] * (f->maxntid[1] ? f->maxntid[1] : 1) * (f->maxntid[2] ? f->maxntid[2] : 1);
    if (!thr)
        thr = (long)f->reqntid[0] * (f->reqntid[1] ? f->reqntid[1] : 1) * (f->reqntid[2] ? f->reqntid[2] : 1);
    if (c->frame > 0)
        perf_remark(f->name, "local-mem", -1, 0,
                    "%ld bytes of local memory a thread (spilled registers, or an array indexed by a value the compiler "
                    "cannot see as a constant); fix: index local arrays only by constants (unrolled loops), keep fewer "
                    "values alive at once%s", c->frame, note);
    if (thr > 0) {
        long t64 = (thr + 63) / 64 * 64, regs = (c->nregs + 2 + 7) / 8 * 8, nb = 65536 / (t64 * regs), need, maxb;
        maxb = 1536 / thr; /* (threads a multiprocessor runs at once: 1536 on sm_8x / sm_120) */
        if (nb < maxb && nb < 32) {
            need = 65536 / (t64 * (nb + 1)) / 8 * 8 - 2; /* the most registers that let nb + 1 blocks run */
            if (need > 0 && need >= c->nregs - 16)
                perf_remark(f->name, "occupancy-regs", 1.0 - (double)nb / (double)(nb + 1), 0,
                            "%d registers a thread: %ld blocks of %ld threads run on a multiprocessor at once; at %ld "
                            "registers %ld would; fix: __launch_bounds__(%ld, %ld) (.minnctapersm), or %d fewer values "
                            "alive at once%s", c->nregs, nb, thr, need, nb + 1, thr, nb + 1, (int)(c->nregs - need), note);
        }
    }
}

/* Registers that only hand a value on made one (px_isel's cl_coalesce) or not: where that was done and the kernel
   then reads or writes the frame, it is made again without, and what reads and writes the frame less often as its
   loops have it (cc_wfr) is kept (the same: the first). Longer lives of the registers made one cost a register
   here and there: one of nwc's large mma kernels (11576 instructions, 248 registers) had 1031 more loads from
   the frame by it. Under PX_FAST too: only kernels that spill pay a second making. PX_NOCOALTRY: the first. */
static int px_compileK(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err)
{
    struct px_code o2;
    const char *e2 = 0;
    int r, r2;
    double w1;
    px_isel_ncoal = 0;
    r = px_compile0(m, f, out, err);
    if (!r || !px_isel_ncoal || cc_wfr <= 0 || getenv("PX_NOCOALTRY"))
        return r;
    w1 = cc_wfr;
    px_isel_nocoal = 1;
    r2 = px_compile0(m, f, &o2, &e2);
    px_isel_nocoal = 0;
    if (getenv("PX_TIGHTLOG"))
        fprintf(stderr, "coalesce: %s: frame operations as the loops run them %.0f with, %.0f without\n", f->name, w1, r2 ? cc_wfr : -1.0);
    if (r2 && cc_wfr < w1) {
        px_code_free(out);
        *out = o2;
    } else {
        if (r2)
            px_code_free(&o2);
        cc_wfr = w1;
    }
    return r;
}

static int px_compile_in(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err)
{
    int r;
    px_isel_forget(); /* (f can stand where the last function compiled stood) */
    px_ra_memo_reset();
    /* Loop invariants made again (px_isel's sink) only where that can buy a block or a smaller frame: the function is
       made without first, and again with them only when its registers hold back the blocks that run at once (.maxntid's
       threads, else 256) or it has a frame. The copies are then taken if they run more blocks, or the same with a frame
       over 64 bytes smaller (PX_SINKFRAME). Made again, the S2R / LDC chains wait at each loop's head where nothing hides
       them; most of the corpus gained nothing from them:
       - mega2 a4's "map out 256 red" reduction: 18 S2R and 50 LDC against 4 and 28, the same 6 blocks, 71.7 -> 59.0 ms;
       - own SASS, ms in kernels on an RTX 5060 Ti, all without: mega2 Q3 train 7386 -> 7274, a4 2840 -> 2754,
         recon's FFT column pass 14.8 -> 14.2 us; ufsm_tiny 166.4 -> 168.8.
       One compile where nothing can be gained, PX_FAST too. PX_SINKALWAYS: always made again (as before); PX_NOSINK:
       never */
    {
        const int always = getenv("PX_SINKALWAYS") != 0, never = getenv("PX_NOSINK") != 0;
        const long sfr = getenv("PX_SINKFRAME") ? atol(getenv("PX_SINKFRAME")) : 64;
        int sunk = 0;
        long thr = f->maxntid[0] ? (long)f->maxntid[0] * (f->maxntid[1] ? f->maxntid[1] : 1) * (f->maxntid[2] ? f->maxntid[2] : 1) : 256;
        thr = (thr + 63) / 64 * 64;
        px_isel_nosink = !always, px_isel_sunk = 0, px_isel_widecand = 0;
        r = px_compileK(m, f, out, err);
        px_isel_nosink = 0;
        if (r && !always && !never && (px_occ(thr, out->nregs) < px_occ(thr, 16) || out->frame > 0)) {
            struct px_code o2;
            const char *e2 = 0;
            int r2, take;
            memset(&o2, 0, sizeof o2);
            px_isel_forget();
            px_ra_memo_reset();
            px_isel_sunk = 0;
            r2 = px_compileK(m, f, &o2, &e2);
            take = r2 && px_isel_sunk > 0 &&
                   (px_occ(thr, o2.nregs) > px_occ(thr, out->nregs) ||
                    (px_occ(thr, o2.nregs) == px_occ(thr, out->nregs) && o2.frame + sfr < out->frame));
            if (getenv("PX_SINKLOG"))
                fprintf(stderr, "sink: %s: without %d registers, frame %ld; with %d, frame %ld (%d copies): %s\n", f->name, out->nregs,
                        out->frame, r2 ? o2.nregs : 0, r2 ? o2.frame : 0, px_isel_sunk, take ? "with" : "without");
            if (take) {
                px_code_free(out);
                *out = o2;
                sunk = 1;
            } else if (r2)
                px_code_free(&o2);
        }
        /* A 64-bit sum of a base and a widened int as one IMAD.WIDE (px_isel, px_isel_wide): made again so where there
           are PX_WIDEMIN (8) such sums, and kept where px_pickcost weighs it less. It frees the widened values' upper
           halves: nwc's mx4 dconv-wgrad kernels (576 threads, 96 registers) 112 -> 64 bytes of frame, 7.1 -> 5.1 ms and
           13.4 -> 9.6 (ptxas 7.7 and 7.1). But where nothing is short of registers, the IMADs take the FMA pipe and make
           the address chains longer: the mx4 wgq kernel 21.2 -> 27.2 ms, ufsm_tiny +2.6%, timesformer +3% (RTX 5060 Ti,
           vast job 1268). px_pickcost weighed the six kernels timed as they ran. PX_WIDEADD: always; PX_NOWIDE: never */
        if (r && !getenv("PX_WIDEADD") && !getenv("PX_NOWIDE") &&
            px_isel_widecand >= (getenv("PX_WIDEMIN") ? atoi(getenv("PX_WIDEMIN")) : 8)) {
            struct px_code o2;
            const char *e2 = 0;
            int r2, take;
            double c1 = 0, c2 = 0;
            memset(&o2, 0, sizeof o2);
            px_isel_forget();
            px_ra_memo_reset();
            px_isel_nosink = !always && !sunk, px_isel_wide = 1;
            r2 = px_compileK(m, f, &o2, &e2);
            px_isel_nosink = 0, px_isel_wide = 0;
            if (r2)
                c1 = px_pickcost(f, out), c2 = px_pickcost(f, &o2);
            take = r2 && c2 < c1;
            if (getenv("PX_WIDELOG"))
                fprintf(stderr, "wide: %s: %d sums; without %d registers, frame %ld, cost %.0f; with %d, %ld, %.0f: %s\n", f->name,
                        px_isel_widecand, out->nregs, out->frame, c1, r2 ? o2.nregs : 0, r2 ? o2.frame : 0, c2, take ? "with" : "without");
            if (take) {
                px_code_free(out);
                *out = o2;
            } else if (r2)
                px_code_free(&o2);
        }
    }
    if (perf_remark_on()) {
        if (r)
            px_remark_code(f, out);
        else if (perf_remark_mcc() && *err && strstr(*err, "not defined here") && strstr(*err, "__mcuda_"))
            perf_remark(f->name, "sass-libcall", -1, 0,
                        "a call of the device library (%.200s): mcc alone does not have it, and the run time appends "
                        "it to the module, where own SASS takes the kernel; not a refusal at run time; fix: none",
                        *err);
        else
            perf_remark(f->name, "sass-refused", -1, 0,
                        "our own SASS does not take this kernel (%.200s): the driver's compiler makes its code; fix: "
                        "none in the source (own SASS)", *err ? *err : "?");
    }
    /* (the target's tables again, whatever px_compile1b left: the scheduler and px_elf read the code with them) */
    sass_tab(sass_sm);
    ss_tab(sass_sm);
    return r;
}

static unsigned rd32(const unsigned char *p)
{
    return (unsigned)p[0] | (unsigned)p[1] << 8 | (unsigned)p[2] << 16 | (unsigned)p[3] << 24;
}

static void wr32(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

static void wr64(unsigned char *p, unsigned long v)
{
    wr32(p, (unsigned)v);
    wr32(p + 4, (unsigned)(v >> 32));
}

/* the function's own attribute section: -1 none */
static int info_of(const struct cubin *cu, int sec)
{
    int k;
    for (k = 1; k < cu->nsec; k++) {
        const struct cu_sec *t = &cu->sec[k];
        if (t->type == CU_SHT_CUDA_INFO && (t->flags & CU_SHF_INFO_LINK) && (int)t->info == sec && t->data)
            return k;
    }
    return -1;
}

/* attributes of the code's places that are not rewritten here: its number, or 0 */
static int foreign_attr(const struct cu_sec *t)
{
    struct cu_attr a[256];
    int n = cubin_attrs(t, a, 256), i;
    if (n < 0 || n >= 256)
        return 0xff;
    for (i = 0; i < n; i++)
        switch (a[i].attr) {
        case 0x1f: case 0x25: case 0x27:
            return a[i].attr;
        }
    return 0;
}

/* the lists of places (EXIT_INSTR_OFFSETS 0x1c, S2RCTAID_INSTR_OFFSETS 0x1d) written anew */
static void put_places(struct cu_sec *t, const struct px_code *c)
{
    struct cu_attr a[260];
    int n = cubin_attrs(t, a, 256), i, j, m = 0, ne = 0, ns = 0, at = -1, nc = 0, nw = 0, add;
    unsigned char *ex = (unsigned char *)malloc((size_t)c->n * 4 + 4), *s2 = (unsigned char *)malloc((size_t)c->n * 4 + 4), *data;
    /* what the threads of a warp do together (SHFL, REDUX, MATCH, VOTE: COOP_GROUP_INSTR_OFFSETS 0x28 with a
       mask id of all ones each, 0x29) and what is warp-wide (REDUX, VOTEU: 0x31), as ptxas lists them */
    unsigned char *co = (unsigned char *)malloc((size_t)c->n * 4 + 4), *on = (unsigned char *)malloc((size_t)c->n * 4 + 4);
    unsigned char *ww = (unsigned char *)malloc((size_t)c->n * 4 + 4);
    size_t len;
    struct cu_attr b[260];
    for (i = 0; i < c->n; i++) {
        {
            char buf[400];
            const char *p;
            sass_print(&c->in[i], 0, buf);
            p = buf[0] == '@' ? strchr(buf, ' ') + 1 : buf;
            if (!strncmp(p, "EXIT", 4))
                wr32(ex + 4 * ne++, (unsigned)i * 16);
            if (!strncmp(p, "S2R ", 4) && strstr(p, "SR_CgaCtaId"))
                wr32(s2 + 4 * ns++, (unsigned)i * 16);
            if (!strncmp(p, "SHFL", 4) || !strncmp(p, "REDUX", 5) || !strncmp(p, "MATCH", 5) || (!strncmp(p, "VOTE", 4) && strncmp(p, "VOTEU", 5))) {
                wr32(co + 4 * nc, (unsigned)i * 16);
                wr32(on + 4 * nc++, 0xffffffffu);
            }
            if (!strncmp(p, "REDUX", 5) || !strncmp(p, "VOTEU", 5))
                wr32(ww + 4 * nw++, (unsigned)i * 16);
        }
    }
    for (i = 0; i < n; i++) {
        if (a[i].attr == 0x1c || a[i].attr == 0x1d) {
            if (at < 0)
                at = m;
            continue;
        }
        /* (lists of ptxas's collective instructions, its indirect branches, annotations, unused load bytes:
           our code has none of the first kind when it gets here, and the others describe ptxas's code) */
        if (a[i].attr == 0x28 || a[i].attr == 0x29 || a[i].attr == 0x31 || a[i].attr == 0x34 || a[i].attr == 0x55 || a[i].attr == 0x44)
            continue;
        b[m++] = a[i];
    }
    if (at < 0)
        at = m;
    /* (both lists go where the first of them was) */
    add = (ne != 0) + (ns != 0) + 2 * (nc != 0) + (nw != 0);
    for (j = m - 1; j >= at; j--)
        b[j + add] = b[j];
    i = at;
    if (ns) {
        b[i].fmt = 4;
        b[i].attr = 0x1d;
        b[i].val = (cu_u16)(ns * 4);
        b[i].payload = s2;
        b[i].off = 0;
        i++;
    }
    if (ne) {
        b[i].fmt = 4;
        b[i].attr = 0x1c;
        b[i].val = (cu_u16)(ne * 4);
        b[i].payload = ex;
        b[i].off = 0;
        i++;
    }
    if (nc) {
        b[i].fmt = 4;
        b[i].attr = 0x28;
        b[i].val = (cu_u16)(nc * 4);
        b[i].payload = co;
        b[i].off = 0;
        i++;
        b[i].fmt = 4;
        b[i].attr = 0x29;
        b[i].val = (cu_u16)(nc * 4);
        b[i].payload = on;
        b[i].off = 0;
        i++;
    }
    if (nw) {
        b[i].fmt = 4;
        b[i].attr = 0x31;
        b[i].val = (cu_u16)(nw * 4);
        b[i].payload = ww;
        b[i].off = 0;
        i++;
    }
    m += add;
    len = cubin_put_attrs(0, b, m);
    data = (unsigned char *)malloc(len + 1);
    cubin_put_attrs(data, b, m);
    free(t->data);
    t->data = data;
    t->size = len;
    free(ex);
    free(s2);
    free(co);
    free(on);
    free(ww);
}

/* the cubin's table of global addresses: variable -> place in constant bank 4 */
static struct {
    char name[160];
    long off;
} gtab[256];
static int ngtab;

static long gslot(const char *name)
{
    int i;
    for (i = 0; i < ngtab; i++)
        if (!strcmp(gtab[i].name, name))
            return gtab[i].off;
    return -1;
}

static void read_gtab(const struct cubin *c)
{
    int k = cubin_find(c, ".rela.nv.constant4"), n, i, ns;
    struct cu_rela r[256];
    struct cu_sym *sy;
    ngtab = 0;
    if (k < 0 || c->sec[k].link >= (cu_u32)c->nsec)
        return;
    n = cubin_relas(&c->sec[k], r, 256);
    ns = (int)(c->sec[c->sec[k].link].size / 24);
    sy = (struct cu_sym *)malloc((size_t)(ns + 1) * sizeof *sy);
    ns = cubin_syms(c, (int)c->sec[k].link, sy, ns);
    for (i = 0; i < n; i++)
        if ((int)r[i].sym < ns && sy[r[i].sym].name && strlen(sy[r[i].sym].name) < sizeof gtab[0].name && !r[i].addend) {
            strcpy(gtab[ngtab].name, sy[r[i].sym].name);
            gtab[ngtab++].off = (long)r[i].off;
        }
    free(sy);
}

/* the .const variables: the symbols of .nv.constant3 */
static struct {
    char name[200];
    long off;
} ctab[256];
static int nctab;

static long cplace(const char *name)
{
    int i;
    for (i = 0; i < nctab; i++)
        if (!strcmp(ctab[i].name, name))
            return ctab[i].off;
    return -1;
}

static void read_ctab(const struct cubin *c)
{
    int k = cubin_find(c, ".nv.constant3"), st = cubin_find(c, ".symtab"), i, ns;
    struct cu_sym *sy;
    nctab = 0;
    if (k < 0 || st < 0)
        return;
    ns = (int)(c->sec[st].size / 24);
    sy = (struct cu_sym *)malloc((size_t)(ns + 1) * sizeof *sy);
    ns = cubin_syms(c, st, sy, ns);
    for (i = 0; i < ns && nctab < 256; i++)
        if (sy[i].shndx == k && (sy[i].info & 15) == 1 && sy[i].name && strlen(sy[i].name) < sizeof ctab[0].name) {
            strcpy(ctab[nctab].name, sy[i].name);
            ctab[nctab++].off = (long)sy[i].value;
        }
    free(sy);
}

static struct px_module *prog[64];
static int nprog;

static const struct px_func *prog_find(const char *name, const struct px_module **m)
{
    int i, k;
    for (i = 0; i < nprog; i++)
        for (k = 0; k < prog[i]->nfn; k++)
            if (prog[i]->fn[k].defined && !strcmp(prog[i]->fn[k].name, name)) {
                *m = prog[i];
                return &prog[i]->fn[k];
            }
    return 0;
}

int px_install(const unsigned char *img, size_t len, const char *ptx, size_t ptxlen, unsigned char **out, size_t *olen,
               FILE *log, char *why)
{
    (void)ptxlen;
    return px_install_texts(&ptx, 1, img, len, out, olen, log, why);
}

int px_install_texts(const char *const *text, int ntext, const unsigned char *img, size_t len, unsigned char **out,
                     size_t *olen, FILE *log, char *why)
{
    struct cubin c;
    struct px_module *m;
    const char *err;
    const struct px_func *(*find0)(const char *, const struct px_module **) = px_isel_find;
    int i, k, done = 0, r = 0, t;
    *out = 0;
    *olen = 0;
    nprog = 0;
    for (t = 0; t < ntext && t < 64; t++) {
        if (!(prog[nprog] = px_parse(text[t], strlen(text[t]), &err))) {
            sprintf(why, "%.200s", err);
            while (nprog)
                px_free(prog[--nprog]);
            return -1;
        }
        px_pairmem(prog[nprog]);
        nprog++;
    }
    if (cubin_read(img, len, &c, why)) {
        while (nprog)
            px_free(prog[--nprog]);
        return -1;
    }
    if (nprog > 1)
        px_isel_find = prog_find;
    read_gtab(&c);
    px_isel_gslot = gslot;
    read_ctab(&c);
    px_isel_cplace = cplace;
    for (i = 1; i < c.nsec && !r; i++) {
        struct cu_sec *s = &c.sec[i];
        const struct px_func *f = 0;
        struct px_code code;
        struct sp_func sf;
        int info, fa, symidx = -1, *ids, j, preg = 0;
        if (s->type != CU_SHT_PROGBITS || !(s->flags & CU_SHF_EXEC) || (s->flags & CU_SHF_MERC) || !s->size)
            continue;
        if (strncmp(s->name, ".text.", 6))
            continue;
        m = 0;
        for (t = 0; t < nprog && !f; t++)
            for (k = 0; k < prog[t]->nfn; k++)
                if (prog[t]->fn[k].defined && prog[t]->fn[k].entry && !strcmp(prog[t]->fn[k].name, s->name + 6)) {
                    f = &prog[t]->fn[k];
                    m = prog[t];
                }
        if (!f)
            continue;
        /* (PX_ONLY / PX_SKIP: a part of a kernel's name; the others, or those, stay ptxas's) */
        if ((getenv("PX_ONLY") && !strstr(f->name, getenv("PX_ONLY"))) || (getenv("PX_SKIP") && strstr(f->name, getenv("PX_SKIP")))) {
            if (log)
                fprintf(log, "px: %s: kept (PX_ONLY / PX_SKIP)\n", f->name);
            continue;
        }
        if (!px_compile(m, f, &code, &err)) {
            if (log)
                fprintf(log, "px: %s: kept (%.200s)\n", f->name, err);
            continue;
        }
        info = info_of(&c, i);
        fa = info < 0 ? 0xff : foreign_attr(&c.sec[info]);
        if (fa || code.nregs + 2 > 255) {
            if (log)
                fprintf(log, "px: %s: kept (attribute 0x%02x of its code is not rewritten yet)\n", f->name, fa);
            px_code_free(&code);
            continue;
        }
        if (sp_lift(&c, i, &sf, why)) {
            if (log)
                fprintf(log, "px: %s: kept (%.200s)\n", f->name, why);
            px_code_free(&code);
            continue;
        }
        while (sf.n)
            sp_delete(&sf, sf.n - 1);
        ids = (int *)malloc((size_t)code.n * sizeof *ids);
        for (j = 0; j < code.n; j++)
            ids[j] = sp_insert(&sf, sf.n, &code.in[j], 0)->id;
        for (j = 0; j < code.n; j++)
            if (code.tgt[j] >= 0)
                sf.v[j].tgt = ids[code.tgt[j]];
        free(ids);
        for (j = 0, k = 0; j < code.n; j++)
            k |= code.in[j].wbar != 7 || code.in[j].rbar != 7 || code.in[j].wait;
        if (getenv("PX_SCHED") && !k) {
            /* (stall counts for arithmetic, sched.c, where everything drains otherwise; not where a line set
               the scoreboard itself) */
            long ns = 0;
            int nid = sf.nextid;
            sf.nextid = sf.n;
            ss_schedule(&sf, &ns);
            sf.nextid = nid;
        }
        r = sp_emit(&sf, why);
        sp_free(&sf);
        if (r) {
            px_code_free(&code);
            break;
        }
        s = &c.sec[i];
        /* the symbol's size, and which symbol it is */
        for (k = 1; k < c.nsec; k++) {
            struct cu_sec *t = &c.sec[k];
            cu_u64 o;
            if (t->type != CU_SHT_SYMTAB || !t->data)
                continue;
            for (o = 0; o + 24 <= t->size; o += 24) {
                unsigned char *y = t->data + o;
                if ((int)(y[6] | y[7] << 8) != i)
                    continue;
                /* (the section's symbol and the function's: both at its start) */
                wr64(y + 8, 0);
                if ((y[4] & 15) == 2) {
                    wr64(y + 16, (unsigned long)s->size);
                    symidx = (int)(o / 24);
                }
            }
        }
        /* the register count: two more than are named, or what ptxas wrote if that is more */
        for (k = 1; k < c.nsec; k++) {
            struct cu_sec *t = &c.sec[k];
            struct cu_attr *a;
            int n, q, max;
            if (t->type != CU_SHT_CUDA_INFO || (t->flags & CU_SHF_INFO_LINK) || !t->data)
                continue;
            max = (int)(t->size / 4) + 1;
            a = (struct cu_attr *)malloc((size_t)max * sizeof *a);
            n = cubin_attrs(t, a, max);
            for (q = 0; q < n; q++)
                if (a[q].fmt == 4 && a[q].val >= 8 && (int)rd32(a[q].payload) == symidx) {
                    if (a[q].attr == 0x2f)
                        preg = (int)rd32(a[q].payload + 4);
                    if (a[q].attr == 0x2f && (int)rd32(a[q].payload + 4) < code.nregs + 2)
                        wr32(t->data + a[q].off + 8, (unsigned)code.nregs + 2);
                    /* FRAME_SIZE, MIN_STACK_SIZE: ptxas may have done without the frame */
                    if ((a[q].attr == 0x11 || a[q].attr == 0x12) && (long)rd32(a[q].payload + 4) < code.frame)
                        wr32(t->data + a[q].off + 8, (unsigned)code.frame);
                }
            free(a);
        }
        put_places(&c.sec[info], &code);
        if (log)
            fprintf(log, "px: %s: ours, %d instructions, %d registers (ptxas states %d, we %d)\n", f->name, code.n, code.nregs, preg, code.nregs + 2);
        px_code_free(&code);
        done++;
    }
    if (!r && cubin_layout(&c, why))
        r = 1;
    if (!r) {
        *olen = cubin_write(&c, out);
        if (!*out) {
            strcpy(why, "out of memory");
            r = 1;
        }
    }
    px_isel_gslot = 0;
    px_isel_cplace = 0;
    px_isel_find = find0;
    cubin_free(&c);
    while (nprog)
        px_free(prog[--nprog]);
    return r ? -1 : done;
}

/* PX_RAFULL=1: a kernel whose threads cap its registers is made with 2 more than the cap allows (reg_limit keeps 2
   back for the count the cubin states, two over those named), and kept where it came out within the cap: the allocator
   with 126 left nwc's mxf4 dconv 32x32 at 124 and a 48-byte frame - the frame's own registers - and with 128 found 126
   and none, which states 128 as ptxas does. Else made again as before. Off by default until timed. */
int px_compile(const struct px_module *m, const struct px_func *f, struct px_code *out, const char **err)
{
    int r, cap;
    if (!getenv("PX_RAFULL") || !atoi(getenv("PX_RAFULL")) || !f->maxntid[0])
        return px_compile_in(m, f, out, err);
    px_ra_nofull = 1;
    cap = px_ra_limit(f);
    px_ra_nofull = 0;
    r = px_compile_in(m, f, out, err);
    if (getenv("PX_RAFULLLOG"))
        fprintf(stderr, "rafull: %s: %d registers, frame %ld, the cap %d: %s\n", f->name, r ? out->nregs : -1, r ? out->frame : -1L, cap,
                r && out->nregs <= cap ? "kept" : "made again");
    if (r && out->nregs <= cap)
        return r;
    if (r)
        px_code_free(out);
    px_ra_nofull = 1;
    r = px_compile_in(m, f, out, err);
    px_ra_nofull = 0;
    return r;
}

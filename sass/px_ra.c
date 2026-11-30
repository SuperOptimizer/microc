/* px_ra.c - registers for a selected function (px_isel.h): each virtual register gets one of the machine's for
 * the whole of its life (linear scan over live intervals).
 *
 * The machine: R0 ... R254 of 32 bits (R1 is the kernel's stack pointer and is left alone; a 64-bit value is
 * an even register and the next), P0 ... P6. An interval runs from the first to the last instruction at which
 * the register is alive (liveness over the blocks, so a loop keeps what it needs), with no holes.
 *
 * When more are alive at once than the machine has, the ones alive there whose intervals reach furthest are
 * put in the frame (above the function's local variables, from R1): each instruction that names one gets a
 * register of its own for it, loaded before the instruction if it reads it and stored after if it writes it,
 * and the allocation is tried again. Predicates and vectors of four are never put there. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "px.h"
#include "px_isel.h"

#define NREG 255
#define NPRED 7

static int ends_block(const struct px_minsn *mi)
{
    return mi->target >= 0 || !strcmp(mi->text, "EXIT");
}

/* how many machine registers a virtual one takes */
static int width(int kind)
{
    return kind == PX_R_B128 ? 4 : kind == PX_R_B64 || kind == PX_R_F64 ? 2 : 1;
}

static int wide(int kind)
{
    return width(kind) > 1;
}

struct iv {
    int v, a, b;
};

static int cmp_iv(const void *x, const void *y)
{
    const struct iv *p = (const struct iv *)x, *q = (const struct iv *)y;
    return p->a != q->a ? (p->a < q->a ? -1 : 1) : (p->v < q->v ? -1 : p->v > q->v);
}



/* ---- the stretches a register is alive in (px_ra's own way, PX_RAHULL: one stretch from the first to the last) ----
 * A place is half an instruction: 2 i where instruction i reads, 2 i + 1 where it writes. */
struct sg {
    int v, s, e;
};

static int cmp_sg(const void *x, const void *y)
{
    const struct sg *p = (const struct sg *)x, *q = (const struct sg *)y;
    return p->v != q->v ? (p->v < q->v ? -1 : 1) : (p->s < q->s ? -1 : p->s > q->s);
}

static int bm_any(const unsigned long *m, int s, int e)
{
    for (; s <= e; s++) {
        if (!(s & 63) && s + 63 <= e) {
            if (m[s >> 6])
                return 1;
            s += 63;
        } else if (m[s >> 6] >> (s & 63) & 1)
            return 1;
    }
    return 0;
}

static void bm_put(unsigned long *m, int s, int e, int on)
{
    for (; s <= e; s++) {
        if (!(s & 63) && s + 63 <= e) {
            m[s >> 6] = on ? ~0ul : 0ul;
            s += 63;
        } else if (on)
            m[s >> 6] |= 1ul << (s & 63);
        else
            m[s >> 6] &= ~(1ul << (s & 63));
    }
}

static int sg_any(const unsigned long *m, const struct sg *g, int n)
{
    int j;
    for (j = 0; j < n; j++)
        if (bm_any(m, g[j].s, g[j].e))
            return 1;
    return 0;
}

static int sg_meet(const struct sg *a, int na, const struct sg *b, int nb)
{
    int i = 0, j = 0;
    while (i < na && j < nb) {
        if (a[i].e < b[j].s)
            i++;
        else if (b[j].e < a[i].s)
            j++;
        else
            return 1;
    }
    return 0;
}

struct ord {
    int v, s;
};

static int cmp_ord(const void *x, const void *y)
{
    const struct ord *p = (const struct ord *)x, *q = (const struct ord *)y;
    return p->s != q->s ? (p->s < q->s ? -1 : 1) : (p->v < q->v ? -1 : p->v > q->v);
}

/* How many registers the function may name. A kernel says how many threads a block has at most (.maxntid) and
   how many blocks must fit a multiprocessor at once (.minnctapersm): the multiprocessor's 65536 registers are
   shared out among those threads, whole warps of them, and the count the cubin states is two more than are
   named. .maxnreg is a limit by itself. */
static int reg_limit(const struct px_func *f)
{
    long lim = NREG - 2, thr = 1, k; /* (the count the cubin states, two more, is at most 255) */
    if (f->maxnreg && (long)f->maxnreg - 2 < lim)
        lim = (long)f->maxnreg - 2;
    if (f->maxntid[0]) {
        for (k = 0; k < 3; k++)
            if (f->maxntid[k])
                thr *= (long)f->maxntid[k];
        thr = (thr + 31) / 32 * 32 * (f->minnctapersm ? (long)f->minnctapersm : 1);
        /* (the count is taken in eights: 640 threads have 96 each, as ptxas gives them, and a launch with
           102 is refused) */
        if (65536 / thr / 8 * 8 - 2 < lim)
            lim = 65536 / thr / 8 * 8 - 2;
    }
    /* (PX_MAXREG: a lower limit, to try what is put in the frame) */
    if (getenv("PX_MAXREG") && atol(getenv("PX_MAXREG")) < lim)
        lim = atol(getenv("PX_MAXREG"));
    /* (PX_REGLIM: this limit whatever the directives say - to measure what the frame costs; a launch may
       be refused) */
    if (getenv("PX_REGLIM"))
        lim = atol(getenv("PX_REGLIM"));
    return lim < 16 ? 16 : (int)lim;
}

/* May a register that is read for the last time at instruction mi be the one mi writes v to? The machine
   reads an instruction's registers before it writes: yes when mi only reads u and only writes v. (Not for a
   matrix product, LDSM or an atomic update, which ptxas is not seen to do it for.) PX_RA0: never. */
static int may_share(const struct px_minsn *mi, int u, int v)
{
    int k, vdef = 0;
    if (strstr(mi->text, "MMA") || !strncmp(mi->text, "LDSM", 4) || !strncmp(mi->text, "ATOM", 4) || getenv("PX_RA0"))
        return 0;
    if (mi->guard == v)
        return 0;
    for (k = 0; k < mi->nop; k++) {
        if (mi->op[k].v == u && mi->op[k].def)
            return 0;
        if (mi->op[k].v == v) {
            if (!mi->op[k].def)
                return 0;
            vdef = 1;
        }
    }
    return vdef;
}

/* a plain copy of one whole register to another: the other, else -1 */
static int copy_of(const struct px_minsn *mi, int v)
{
    if ((strcmp(mi->text, "MOV \1" "0, \1" "1") && strcmp(mi->text, "MOV.64 \1" "0, \1" "1")) || mi->nop != 2 || mi->op[0].v != v || !mi->op[0].def ||
        mi->op[1].def || mi->op[0].half || mi->op[1].half)
        return -1;
    return mi->op[1].v;
}

/* ---- values that are the same in every thread ----
 * A register written once, without a guard, by an instruction that only computes from registers of that kind,
 * constants or the kernel's parameters has one value in every thread at all times. When such a register must
 * leave the machine registers it goes to a uniform register (UR16 ... UR62; ptxas keeps such values there
 * from the start) and not to the frame: R2UR after the instruction that writes it, MOV from it where it is
 * read - no load, no store. PX_NOUR: to the frame like the others. */
#define UR_BASE 0x40000000L
#define UR_FIRST 16
#define UR_LAST 62

static int ur_pure(const struct px_minsn *mi)
{
    static const char *const ok[] = {"MOV", "SEL", "LOP3", "IADD", "SHF", "IMAD", "PRMT", "LEA", "ISETP", "VIMNMX", "IABS", "POPC", "BREV", "FLO", "PLOP3", 0};
    char m[40];
    int k, n = 0;
    const char *p = mi->text;
    if (!*p || mi->guard >= 0 || mi->target >= 0 || mi->nop < 1 || mi->nop > 9 || strchr(mi->text, '%'))
        return 0;
    if (!strncmp(mi->text, "LDC", 3))
        return mi->nop == 1 && strstr(mi->text, ", c[0x0][0x") != 0;
    if (strchr(mi->text, '['))
        return 0;
    while (*p && *p != ' ' && *p != '.' && n < 39)
        m[n++] = *p++;
    m[n] = 0;
    for (k = 0; ok[k]; k++)
        if (!strcmp(m, ok[k]))
            return 1;
    return 0;
}

static unsigned char *uniform(const struct px_mfunc *o)
{
    int nv = o->nv, i, k, ch;
    unsigned char *u = (unsigned char *)calloc((size_t)nv + 1, 1), *nd = (unsigned char *)calloc((size_t)nv + 1, 1);
    int *di = (int *)malloc((size_t)(nv + 1) * sizeof(int));
    for (i = 0; i < o->ni; i++)
        for (k = 0; k < o->i[i].nop; k++)
            if (o->i[i].op[k].def) {
                int v = o->i[i].op[k].v;
                if (nd[v] < 2)
                    nd[v]++;
                di[v] = i;
                /* (one write of the whole register: not a half, not 32 bits of a wider one) */
                if (o->i[i].op[k].half || o->i[i].op[k].def == 3 || k != 0 ||
                    (wide(o->vkind[v]) && !strstr(o->i[i].text, "64") && !strstr(o->i[i].text, "WIDE")) || o->vkind[v] == PX_R_B128)
                    nd[v] = 2;
            }
    for (i = 0; i < o->npack; i++) {
        nd[o->pack[i].g] = 2;
        for (k = 0; k < o->pack[i].n; k++)
            nd[o->pack[i].v[k]] = 2;
    }
    do {
        ch = 0;
        for (i = 0; i < nv; i++)
            if (!u[i] && nd[i] == 1) {
                const struct px_minsn *mi = &o->i[di[i]];
                int ok = ur_pure(mi);
                for (k = 1; k < mi->nop && ok; k++)
                    if (mi->op[k].def || !u[mi->op[k].v])
                        ok = 0;
                if (ok) {
                    u[i] = 1;
                    ch = 1;
                }
            }
    } while (ch);
    free(nd);
    free(di);
    return u;
}

/* Of each register: where in constant bank 0 its value stands, if its one write is a load from there (a
   parameter of the kernel) - such a register is read again from the bank where it is needed and takes neither
   a place in the frame nor a uniform register (PX_NOLDCR: it does); else -1. */
#define LDC_BASE 0x20000000L
static long *bank0(const struct px_mfunc *o)
{
    int nv = o->nv, i, k;
    long *off = (long *)malloc((size_t)(nv + 1) * sizeof(long));
    unsigned char *nd = (unsigned char *)calloc((size_t)nv + 1, 1);
    for (i = 0; i < nv; i++)
        off[i] = -1;
    for (i = 0; i < o->ni; i++)
        for (k = 0; k < o->i[i].nop; k++)
            if (o->i[i].op[k].def) {
                int v = o->i[i].op[k].v;
                const struct px_minsn *mi = &o->i[i];
                const char *b = strstr(mi->text, ", c[0x0][0x");
                if (nd[v] < 2)
                    nd[v]++;
                off[v] = -1;
                if (nd[v] == 1 && b && mi->nop == 1 && mi->guard < 0 && !mi->op[k].half && mi->op[k].def != 3 && o->vkind[v] != PX_R_B128 &&
                    (!strncmp(mi->text, "LDC \1", 5) ? !wide(o->vkind[v]) : !strncmp(mi->text, "LDC.64 \1", 8) && width(o->vkind[v]) == 2))
                    off[v] = strtol(b + 11, 0, 16);
            }
    for (i = 0; i < o->npack; i++) {
        off[o->pack[i].g] = -1;
        for (k = 0; k < o->pack[i].n; k++)
            off[o->pack[i].v[k]] = -1;
    }
    free(nd);
    return off;
}

/* The loads and stores of the values that went to uniform registers (their slots are from UR_BASE), as what
   they are there. Returns the new count; *pi may be another array. */
static int ur_rewrite(struct px_minsn **pi, int n)
{
    struct px_minsn *in = *pi, *out = (struct px_minsn *)malloc(((size_t)n * 2 + 2) * sizeof *out);
    int i, m = 0;
    for (i = 0; i < n; i++) {
        struct px_minsn cur = in[i];
        const char *b = strstr(cur.text, "[R1+0x");
        long off = b ? strtol(b + 6, 0, 16) : -1;
        if (off >= LDC_BASE && off < UR_BASE && (!strncmp(cur.text, "LDL", 3) || !strncmp(cur.text, "STL", 3))) {
            /* (a parameter: read from the bank; its store is nothing) */
            if (cur.text[0] == 'L') {
                sprintf(cur.text, "LDC%s \1" "0, c[0x0][0x%lx]", cur.text[3] == '.' ? ".64" : "", off - LDC_BASE);
                out[m++] = cur;
            } else if (cur.label >= 0) {
                cur.text[0] = 0;
                cur.nop = 0;
                out[m++] = cur;
            }
        } else if (off >= UR_BASE && (!strncmp(cur.text, "LDL", 3) || !strncmp(cur.text, "STL", 3))) {
            int ur = (int)((off - UR_BASE) / 4), w64 = cur.text[3] == '.';
            if (cur.text[0] == 'L') {
                sprintf(cur.text, "MOV%s \1" "0, UR%d", w64 ? ".64" : "", ur);
                out[m++] = cur;
            } else {
                sprintf(cur.text, "R2UR UR%d, \1" "0", ur);
                out[m++] = cur;
                if (w64) {
                    cur.label = -1;
                    sprintf(cur.text, "R2UR UR%d, \1" "0", ur + 1);
                    cur.op[0].half = 1;
                    out[m++] = cur;
                }
            }
        } else
            out[m++] = cur;
    }
    free(in);
    *pi = out;
    return m;
}

/* one try; 0 with *nvict registers to put in memory (none: it cannot be helped) */
/* What the uses of a register are divided by to say how well it can go to memory: its length (PX_RADN=1),
   the root of it (2), nothing (0). */
static double ra_lenw(double len)
{
    static int mode = -1;
    double x = len, y;
    int i;
    if (mode < 0)
        mode = getenv("PX_RADN") ? atoi(getenv("PX_RADN")) : 1;
    if (mode == 1)
        return len;
    if (mode == 0)
        return 1;
    for (i = 0; i < 30; i++) {
        y = 0.5 * (x + len / x);
        x = y;
    }
    if (mode == 3) { /* (the fourth root) */
        double l2 = x;
        for (i = 0; i < 30; i++)
            x = 0.5 * (x + l2 / x);
    }
    return x;
}

static int ra_try(struct px_mfunc *o, const char **err, const unsigned char *nospill, int nns, int **vict, int *nvict)
{
    static char errbuf[200];
    int ni = o->ni, nv = o->nv, nb = 0, i, k, b, w = (nv + 31) / 32, ch, nstmt = o->nlab;
    int *blk = (int *)malloc((size_t)(ni + 1) * sizeof(int)), *first, *last, *lab2blk, *lo, *hi, *act, nact = 0, niv = 0;
    unsigned *in, *out, *gen, *kill;
    struct iv *ivs;
    double *cost;
    int *labpos, *depth;
    unsigned char *cnd = 0;
    int cndmax = getenv("PX_RACNDMAX") ? atoi(getenv("PX_RACNDMAX")) : 8;
    double cndf = getenv("PX_RACNDF") ? atoi(getenv("PX_RACNDF")) / 100.0 : 0.5;
    unsigned char usedr[NREG + 1], usedp[NPRED];
    int nreg = reg_limit(o->f), *vl = 0, nvl = 0, capvl = 0;
    *nvict = 0;
    *vict = 0;
    free(o->phys);
    o->phys = (int *)malloc((size_t)(nv + 1) * sizeof(int));
    o->nregs = 2;
    /* blocks */
    for (i = 0; i < ni; i++) {
        if (i && (o->i[i].label >= 0 || ends_block(&o->i[i - 1])))
            nb++;
        blk[i] = nb;
    }
    nb = ni ? nb + 1 : 0;
    first = (int *)malloc((size_t)(2 * nb + 2) * sizeof(int));
    last = first + nb + 1;
    lab2blk = (int *)malloc((size_t)(nstmt + 1) * sizeof(int));
    for (i = 0; i <= nstmt; i++)
        lab2blk[i] = -1;
    for (i = 0; i < ni; i++) {
        if (!i || blk[i] != blk[i - 1])
            first[blk[i]] = i;
        last[blk[i]] = i;
        if (o->i[i].label >= 0)
            lab2blk[o->i[i].label] = blk[i];
    }
    in = (unsigned *)calloc((size_t)(4 * nb + 1) * (size_t)(w + 1), sizeof(unsigned));
    out = in + (size_t)nb * w;
    gen = out + (size_t)nb * w;
    kill = gen + (size_t)nb * w;
#define BIT(set, bb, v) ((set)[(size_t)(bb) * w + ((v) >> 5)] >> ((v) & 31) & 1)
#define SET(set, bb, v) ((set)[(size_t)(bb) * w + ((v) >> 5)] |= 1u << ((v) & 31))
    for (i = 0; i < ni; i++) {
        const struct px_minsn *mi = &o->i[i];
        b = blk[i];
        if (mi->guard >= 0 && !BIT(kill, b, mi->guard))
            SET(gen, b, mi->guard);
        /* (what is read first; a 64-bit register written by halves, or anything written under a guard, is read too) */
        for (k = 0; k < mi->nop; k++) {
            /* (a write of one part of a wider register by a MOV keeps the rest: it is read too) */
            int v = mi->op[k].v, partial = mi->op[k].def && mi->op[k].def != 4 && (mi->guard >= 0 || mi->op[k].def != 2) && (mi->guard >= 0 || mi->op[k].def == 3 || (wide(o->vkind[v]) && (mi->op[k].half || !strncmp(mi->text, "MOV \1", 5))));
            if ((!mi->op[k].def || partial) && !BIT(kill, b, v))
                SET(gen, b, v);
        }
        for (k = 0; k < mi->nop; k++)
            if (mi->op[k].def && (mi->guard < 0 || mi->op[k].def == 4))
                SET(kill, b, mi->op[k].v);
    }
    do {
        ch = 0;
        for (b = nb; b-- > 0;) {
            const struct px_minsn *mi = &o->i[last[b]];
            int uncond = (mi->target >= 0 || !strcmp(mi->text, "EXIT")) && mi->guard < 0 && !mi->fall, t = mi->target >= 0 ? lab2blk[mi->target] : -1;
            /* (BSSY names where the paths meet again and goes on to the next instruction: nothing gets
               from it to there but by those paths. Taken for a way on, it made every register written on
               both sides of a branch alive from the function's first instruction - 158 of them in the fp4
               wgrad kernel, with 94 to be had. PX_BSSYEDGE: as it was) */
            if (t >= 0 && !strncmp(mi->text, "BSSY", 4) && !getenv("PX_BSSYEDGE"))
                t = -1, uncond = 0;
            if (!uncond && b + 1 < nb)
                for (k = 0; k < w; k++)
                    out[(size_t)b * w + k] |= in[(size_t)(b + 1) * w + k];
            if (t >= 0)
                for (k = 0; k < w; k++)
                    out[(size_t)b * w + k] |= in[(size_t)t * w + k];
            for (k = 0; k < w; k++) {
                unsigned x = gen[(size_t)b * w + k] | (out[(size_t)b * w + k] & ~kill[(size_t)b * w + k]);
                if (x != in[(size_t)b * w + k]) {
                    in[(size_t)b * w + k] = x;
                    ch = 1;
                }
            }
        }
    } while (ch);
    /* intervals */
    lo = (int *)malloc((size_t)(2 * nv + 2) * sizeof(int));
    hi = lo + nv + 1;
    for (i = 0; i < nv; i++) {
        lo[i] = ni;
        hi[i] = -1;
    }
#define EXT(v, p) do { if ((p) < lo[v]) lo[v] = (p); if ((p) > hi[v]) hi[v] = (p); } while (0)
    for (b = 0; b < nb; b++)
        for (k = 0; k < w; k++) {
            unsigned x = in[(size_t)b * w + k], y = out[(size_t)b * w + k];
            int q;
            for (q = 0; q < 32 && (x | y) >> q; q++) {
                if (x >> q & 1)
                    EXT(k * 32 + q, first[b]);
                if (y >> q & 1)
                    EXT(k * 32 + q, last[b]);
            }
        }
    for (i = 0; i < ni; i++) {
        if (o->i[i].guard >= 0)
            EXT(o->i[i].guard, i);
        for (k = 0; k < o->i[i].nop; k++)
            EXT(o->i[i].op[k].v, i);
    }
    /* what it would cost to keep a register in memory: its uses, those in loops counted 8 times for each loop
       around them */
    cost = (double *)calloc((size_t)nv + 1, sizeof *cost);
    labpos = (int *)malloc((size_t)(nstmt + ni + 2) * sizeof(int));
    depth = labpos + nstmt + 1;
    for (i = 0; i < ni; i++) {
        depth[i] = 0;
        if (o->i[i].label >= 0)
            labpos[o->i[i].label] = i;
    }
    if (nb <= 24000 && !getenv("PX_RA0")) {
        /* The loops a block is in: a way back is an edge to a block that every path to its source passes
           (dm: those blocks, a set for each block), the loop what reaches the source without passing that
           block. Several ways back to one block are one loop. */
        size_t W = ((size_t)nb + 63) / 64;
        unsigned long *dm = (unsigned long *)malloc(((size_t)nb + 1) * W * sizeof *dm), *tmpd = (unsigned long *)malloc((W + 1) * sizeof *tmpd);
        int *pc = (int *)calloc((size_t)nb * 5 + 8, sizeof(int)), *pl = pc + nb + 2, *bd = pl + 2 * nb + 2, *stk, *mark, sp, e, again;
        unsigned char *reach = (unsigned char *)calloc((size_t)nb + 1, 1);
        stk = (int *)malloc(((size_t)nb * 2 + 2) * sizeof(int));
        mark = stk + nb + 1;
#define SUCC(b, s0, s1) do { const struct px_minsn *m_ = &o->i[last[b]]; int u_ = (m_->target >= 0 || !strcmp(m_->text, "EXIT")) && m_->guard < 0 && !m_->fall; \
        s0 = !u_ && (b) + 1 < nb ? (b) + 1 : -1; s1 = m_->target >= 0 && strncmp(m_->text, "BSSY", 4) ? lab2blk[m_->target] : -1; } while (0)
        for (b = 0; b < nb; b++) {
            int s0, s1;
            SUCC(b, s0, s1);
            if (s0 >= 0)
                pc[s0 + 1]++;
            if (s1 >= 0)
                pc[s1 + 1]++;
        }
        for (b = 0; b < nb; b++)
            pc[b + 1] += pc[b];
        for (b = 0; b < nb; b++)
            bd[b] = pc[b];
        for (b = 0; b < nb; b++) {
            int s0, s1;
            SUCC(b, s0, s1);
            if (s0 >= 0)
                pl[bd[s0]++] = b;
            if (s1 >= 0)
                pl[bd[s1]++] = b;
        }
        /* (what can be reached at all) */
        sp = 0;
        if (nb) {
            stk[sp++] = 0;
            reach[0] = 1;
        }
        while (sp) {
            int s0, s1;
            b = stk[--sp];
            SUCC(b, s0, s1);
            if (s0 >= 0 && !reach[s0]) {
                reach[s0] = 1;
                stk[sp++] = s0;
            }
            if (s1 >= 0 && !reach[s1]) {
                reach[s1] = 1;
                stk[sp++] = s1;
            }
        }
        memset(dm, 0xff, (size_t)nb * W * sizeof *dm);
        if (nb) {
            memset(dm, 0, W * sizeof *dm);
            dm[0] = 1;
        }
        do {
            again = 0;
            for (b = 1; b < nb; b++) {
                size_t x;
                if (!reach[b])
                    continue;
                memset(tmpd, 0xff, W * sizeof *tmpd);
                for (e = pc[b]; e < pc[b + 1]; e++)
                    if (reach[pl[e]])
                        for (x = 0; x < W; x++)
                            tmpd[x] &= dm[(size_t)pl[e] * W + x];
                tmpd[(size_t)b / 64] |= 1ul << (b % 64);
                if (memcmp(tmpd, dm + (size_t)b * W, W * sizeof *tmpd)) {
                    memcpy(dm + (size_t)b * W, tmpd, W * sizeof *tmpd);
                    again = 1;
                }
            }
        } while (again);
        for (b = 0; b < nb; b++)
            bd[b] = 0, mark[b] = -1;
        for (b = 0; b < nb; b++) {
            /* (b as the head of a loop) */
            sp = 0;
            for (e = pc[b]; e < pc[b + 1]; e++) {
                int u = pl[e];
                if (reach[u] && (dm[(size_t)u * W + (size_t)b / 64] >> (b % 64) & 1) && mark[u] != b) {
                    mark[u] = b;
                    stk[sp++] = u;
                }
            }
            if (!sp)
                continue;
            if (mark[b] != b) { /* (else it goes back to itself: counted below) */
                mark[b] = b;
                bd[b]++;
            }
            while (sp) {
                int u = stk[--sp];
                bd[u]++;
                if (u == b)
                    continue;
                for (e = pc[u]; e < pc[u + 1]; e++)
                    if (reach[pl[e]] && mark[pl[e]] != b) {
                        mark[pl[e]] = b;
                        stk[sp++] = pl[e];
                    }
            }
        }
        /* How many branches a block hangs on within its loops: a block x with two ways on, one of them to
           a block s that only x leads to and that is no way out of x's loop, makes everything s dominates
           run less often than x - counted half as often below (PX_RACND=0: not; the hot path of the fp4
           wgrad kernel is the loop heads that skip their bodies, and their counters were in the frame). */
        if (!getenv("PX_RACND") || atoi(getenv("PX_RACND")) > 0) {
            int x;
            cnd = (unsigned char *)calloc((size_t)ni + 1, 1);
            for (x = 0; x < nb; x++) {
                int s0, s1, sx[2], q, nx = 0;
                if (!reach[x])
                    continue;
                SUCC(x, s0, s1);
                if (s0 < 0 || s1 < 0 || s0 == s1)
                    continue;
                if (pc[s0 + 1] - pc[s0] == 1 && bd[s0] >= bd[x])
                    sx[nx++] = s0;
                if (pc[s1 + 1] - pc[s1] == 1 && bd[s1] >= bd[x])
                    sx[nx++] = s1;
                for (q = 0; q < nx; q++)
                    for (b = 0; b < nb; b++)
                        if (reach[b] && bd[b] >= bd[x] && (dm[(size_t)b * W + (size_t)sx[q] / 64] >> (sx[q] % 64) & 1) && cnd[first[b]] < 40)
                            cnd[first[b]]++;
            }
            for (i = 0; i < ni; i++)
                cnd[i] = cnd[first[blk[i]]];
        }
        for (i = 0; i < ni; i++)
            depth[i] = bd[blk[i]] - (i ? bd[blk[i - 1]] : 0); /* (as differences: summed below) */
        free(dm);
        free(tmpd);
        free(pc);
        free(reach);
        free(stk);
    } else
        for (i = 0; i < ni; i++)
            if (o->i[i].target >= 0 && lab2blk[o->i[i].target] >= 0 && labpos[o->i[i].target] <= i && strncmp(o->i[i].text, "BSSY", 4)) {
                depth[labpos[o->i[i].target]]++;
                if (i + 1 < ni)
                    depth[i + 1]--;
            }
    for (i = 0; i < ni; i++) {
        double wt = 1;
        int d;
        if (i)
            depth[i] += depth[i - 1];
        for (d = 0; d < depth[i] && d < 6; d++)
            wt *= 8;
        for (d = 0; cnd && d < cnd[i] && d < cndmax; d++)
            wt *= cndf;
        if (o->i[i].guard >= 0)
            cost[o->i[i].guard] += wt;
        for (k = 0; k < o->i[i].nop; k++)
            cost[o->i[i].op[k].v] += wt;
    }
    if (!getenv("PX_RAHULL") && !getenv("PX_RA0")) {
        /* Each register in the stretches it is alive in, and a machine register taken only for those: two
           registers whose stretches do not meet may have the same one, though one begins before the other
           ends. In the order they begin; where none is free, the registers that are in the way at the place
           cheapest to clear go to memory, or this one if it is cheaper (uses for the length alive). */
        struct sg *sg = 0, *g2;
        int rlast[260], rhi = 0, ragap = getenv("PX_RAGAP") ? atoi(getenv("PX_RAGAP")) : 24;
        int nsg = 0, capsg = 0, *end = (int *)malloc((size_t)(3 * nv + 3) * sizeof(int)), *lst = 0, capl = 0, *six = end + nv + 1, *sct = six + nv + 1, nl, npl = 2 * ni + 2;
        int *map = (int *)malloc((size_t)(nv + 1) * sizeof(int)), nord = 0, x, y, fail = 0;
        size_t W = ((size_t)npl + 63) / 64;
        unsigned long *occ = (unsigned long *)calloc((size_t)(nreg + NPRED + 1) * W, sizeof(unsigned long));
        int **own = (int **)calloc((size_t)nreg + 1, sizeof(int *)), *nown = (int *)calloc((size_t)(2 * nreg + 2), sizeof(int)), *cown = nown + nreg + 1;
        struct ord *ord = (struct ord *)malloc((size_t)(nv + 1) * sizeof *ord);
        double *len = (double *)calloc((size_t)nv + 1, sizeof(double));
#define PUSH(v_, s_, e_) do { if (nsg == capsg) { capsg = capsg ? 2 * capsg : 4096; sg = (struct sg *)realloc(sg, (size_t)capsg * sizeof *sg); } \
        sg[nsg].v = (v_); sg[nsg].s = (s_); sg[nsg].e = (e_); nsg++; } while (0)
#define LST(v_) do { if (nl == capl) { capl = capl ? 2 * capl : 1024; lst = (int *)realloc(lst, (size_t)capl * sizeof(int)); } lst[nl++] = (v_); } while (0)
        for (i = 0; i < nv; i++) {
            end[i] = -1;
            map[i] = i;
            o->phys[i] = -1;
        }
        for (i = 0; i < o->npack; i++)
            for (k = 0; k < o->pack[i].n; k++)
                map[o->pack[i].v[k]] = o->pack[i].g;
        for (b = 0; b < nb; b++) {
            nl = 0;
            for (k = 0; k < w; k++) {
                unsigned yb = out[(size_t)b * w + k];
                int q;
                for (q = 0; q < 32 && yb >> q; q++)
                    if (yb >> q & 1) {
                        end[k * 32 + q] = 2 * last[b] + 1;
                        LST(k * 32 + q);
                    }
            }
            for (i = last[b]; i >= first[b]; i--) {
                const struct px_minsn *mi = &o->i[i];
                int noshare = strstr(mi->text, "MMA") || !strncmp(mi->text, "LDSM", 4) || !strncmp(mi->text, "ATOM", 4);
#define PARTIAL(k_) (mi->op[k_].def && mi->op[k_].def != 4 && (mi->guard >= 0 || mi->op[k_].def != 2) && (mi->guard >= 0 || mi->op[k_].def == 3 || \
                     (wide(o->vkind[mi->op[k_].v]) && (mi->op[k_].half || !strncmp(mi->text, "MOV \1", 5)))))
                for (k = 0; k < mi->nop; k++)
                    if (mi->op[k].def && !PARTIAL(k)) {
                        int v = mi->op[k].v;
                        PUSH(v, 2 * i + 1, end[v] >= 0 ? end[v] : 2 * i + 1);
                        end[v] = -1;
                    }
                for (k = 0; k < mi->nop; k++)
                    if (mi->op[k].def && PARTIAL(k)) {
                        int v = mi->op[k].v;
                        if (end[v] < 0) {
                            end[v] = 2 * i + 1;
                            LST(v);
                        }
                    }
                for (k = 0; k < mi->nop; k++)
                    if (!mi->op[k].def) {
                        int v = mi->op[k].v;
                        if (end[v] < 0) {
                            end[v] = noshare ? 2 * i + 1 : 2 * i;
                            LST(v);
                        }
                    }
                if (mi->guard >= 0 && end[mi->guard] < 0) {
                    end[mi->guard] = 2 * i;
                    LST(mi->guard);
                }
            }
            for (x = 0; x < nl; x++)
                if (end[lst[x]] >= 0) {
                    PUSH(lst[x], 2 * first[b], end[lst[x]]);
                    end[lst[x]] = -1;
                }
        }
#undef PARTIAL
        for (i = 0; i < nsg; i++)
            sg[i].v = map[sg[i].v];
        qsort(sg, (size_t)nsg, sizeof *sg, cmp_sg);
        for (i = 0; i < nv; i++)
            six[i] = sct[i] = 0;
        for (i = 0, k = 0; i < nsg; i++) {
            if (k && sg[k - 1].v == sg[i].v && sg[i].s <= sg[k - 1].e + 1) {
                if (sg[i].e > sg[k - 1].e)
                    sg[k - 1].e = sg[i].e;
            } else
                sg[k++] = sg[i];
        }
        nsg = k;
        for (i = 0; i < nsg; i++) {
            if (!sct[sg[i].v]) {
                six[sg[i].v] = i;
                ord[nord].v = sg[i].v;
                ord[nord].s = sg[i].s;
                nord++;
            }
            sct[sg[i].v]++;
            len[sg[i].v] += sg[i].e - sg[i].s + 1;
        }
        /* (the cost of a pack: its registers') */
        for (i = 0; i < nv; i++)
            if (map[i] != i)
                cost[map[i]] += cost[i];
        if (getenv("PX_PRESSLOG")) {
            /* (how many registers are alive at each place, before any goes to memory: the most, and at
               the statement on line PX_PRESSLOG - or where the most are - which, with the uses counted and
               the length) */
            static int once;
            if (!once) {
                int *pr = (int *)calloc((size_t)npl + 2, sizeof(int)), mx = 0, at = 0, want = atoi(getenv("PX_PRESSLOG")), q, hist[8];
                once = 1;
                memset(hist, 0, sizeof hist);
                for (i = 0; i < nsg; i++)
                    if (o->vkind[sg[i].v] != PX_R_PRED) {
                        pr[sg[i].s] += width(o->vkind[sg[i].v]);
                        pr[sg[i].e + 1] -= width(o->vkind[sg[i].v]);
                    }
                for (i = 1; i <= npl; i++)
                    pr[i] += pr[i - 1];
                for (i = 0; i < npl; i++) {
                    if (pr[i] > mx)
                        mx = pr[i], at = i;
                    if (!(i & 1))
                        hist[pr[i] >= nreg + 40 ? 7 : pr[i] >= nreg + 20 ? 6 : pr[i] >= nreg + 10 ? 5 : pr[i] >= nreg ? 4 : pr[i] >= nreg - 10 ? 3 : pr[i] >= nreg - 30 ? 2 : 1]++;
                }
                if (want > 0)
                    for (i = 0; i < ni; i++)
                        if (o->i[i].stmt >= 0 && o->i[i].stmt < o->f->nst && o->f->st[o->i[i].stmt].line >= want) {
                            at = 2 * i;
                            break;
                        }
                fprintf(stderr, "pressure: limit %d, most %d; instructions with < limit-30: %d, -30..-10: %d, -10..0: %d, 0..10 over: %d, 10..20: %d, 20..40: %d, more: %d\n", nreg, mx, hist[1], hist[2],
                        hist[3], hist[4], hist[5], hist[6], hist[7]);
                fprintf(stderr, "at instruction %d (%d alive, line %ld):\n", at / 2, pr[at],
                        at / 2 < ni && o->i[at / 2].stmt >= 0 && o->i[at / 2].stmt < o->f->nst ? o->f->st[o->i[at / 2].stmt].line : -1L);
                for (i = 0; i < nsg; i++)
                    if (sg[i].s <= at && sg[i].e >= at) {
                        int v = sg[i].v, fd = -1, nu_ = 0, nd_ = 0;
                        for (q = 0; q < ni; q++)
                            for (k = 0; k < o->i[q].nop; k++)
                                if (map[o->i[q].op[k].v] == v) {
                                    if (o->i[q].op[k].def) {
                                        nd_++;
                                        if (fd < 0)
                                            fd = q;
                                        if (getenv("PX_PRESSDEFS"))
                                            fprintf(stderr, "    def v%d at %d%s%s def%d: %.40s\n", v, q, o->i[q].guard >= 0 ? " guarded" : "", o->i[q].op[k].half ? " half" : "",
                                                    o->i[q].op[k].def, o->i[q].text);
                                    } else
                                        nu_++;
                                }
                        fprintf(stderr, "  v%d w%d cost %.0f len %d defs %d uses %d seg %d-%d: %.44s\n", v, width(o->vkind[v]), (double)cost[v], (int)len[v], nd_, nu_, sg[i].s / 2,
                                sg[i].e / 2, fd >= 0 ? o->i[fd].text : "");
                    }
                free(pr);
            }
        }
        qsort(ord, (size_t)nord, sizeof *ord, cmp_ord);
        bm_put(occ + W, 0, npl - 1, 1); /* (R1: the stack pointer) */
#define OCC(r_) (occ + (size_t)(r_) * W)
#define DN(v_) (cost[v_] / ra_lenw((double)(len[v_] > 0 ? len[v_] : 1)))
#define CANT(v_) (o->vkind[v_] == PX_R_PRED || o->vkind[v_] == PX_R_B128 || ((v_) < nns && nospill[v_]))
        for (i = 0; i < 260; i++)
            rlast[i] = -(1 << 20);
        rhi = 0;
        for (i = 0; i < nord && !fail; i++) {
            int v = ord[i].v, kind = o->vkind[v], wd = width(kind), r = -1, j, q;
            g2 = sg + six[v];
            if (kind == PX_R_PRED) {
                for (j = 0; j < NPRED && r < 0; j++)
                    if (!sg_any(OCC(nreg + j), g2, sct[v]))
                        r = j;
                if (r < 0) {
                    sprintf(errbuf, "%s: more predicates alive at once than the machine has (at instruction %d of %d)", o->f->name, ord[i].s / 2, ni);
                    *err = errbuf;
                    fail = 2;
                    break;
                }
                for (j = 0; j < sct[v]; j++)
                    bm_put(OCC(nreg + r), g2[j].s, g2[j].e, 1);
                o->phys[v] = r;
                continue;
            }
            {
                int src = map[v] == v && ord[i].s / 2 < ni ? copy_of(&o->i[ord[i].s / 2], v) : -1, step = wd == 1 ? 1 : wd, from = wd == 4 ? 4 : wd == 2 ? 2 : 0;
                if (src >= 0 && o->phys[src] >= 0 && width(o->vkind[src]) == wd && o->phys[src] + wd <= nreg) {
                    for (q = 0; q < wd && !sg_any(OCC(o->phys[src] + q), g2, sct[v]); q++)
                        ;
                    if (q == wd)
                        r = o->phys[src];
                }
                /* Of the registers in use so far that are free for it: the lowest one that nothing has held
                   for ragap places before it begins, or else the one free the longest - a register written
                   again right after its last reader makes the scheduler wait for that reader (a matrix
                   product reads late: it drained, 15 cycles each). PX_RAGAP=0: the lowest free one. */
                if (r < 0 && ragap > 0) {
                    int bj = -1, bg = -1;
                    for (j = from; j + wd <= rhi && j + wd <= nreg; j += step) {
                        int gp = 1 << 30;
                        for (q = 0; q < wd && !sg_any(OCC(j + q), g2, sct[v]); q++)
                            if (g2[0].s - rlast[j + q] < gp)
                                gp = g2[0].s - rlast[j + q];
                        if (q < wd)
                            continue;
                        if (gp >= 2 * ragap) {
                            bj = j;
                            break;
                        }
                        if (gp > bg)
                            bg = gp, bj = j;
                    }
                    r = bj;
                }
                for (j = from; j + wd <= nreg && r < 0; j += step) {
                    for (q = 0; q < wd && !sg_any(OCC(j + q), g2, sct[v]); q++)
                        ;
                    if (q == wd)
                        r = j;
                }
                if (r < 0) {
                    /* the place cheapest to clear */
                    int bp = -1;
                    double pd = 0;
                    for (j = from; j + wd <= nreg; j += step) {
                        double d = 0;
                        int bad = j <= 1 && j + wd > 1;
                        for (q = 0; q < wd && !bad; q++)
                            for (x = 0; x < nown[j + q] && !bad; x++) {
                                int u = own[j + q][x];
                                if (!sg_meet(sg + six[u], sct[u], g2, sct[v]))
                                    continue;
                                if (CANT(u))
                                    bad = 1;
                                else if (o->phys[u] == j + q || o->phys[u] < j) /* (once for a wider one) */
                                    d += DN(u);
                            }
                        if (!bad && (bp < 0 || d < pd)) {
                            bp = j;
                            pd = d;
                        }
                    }
                    if (bp < 0 || (!CANT(v) && pd >= DN(v))) {
                        if (CANT(v)) {
                            sprintf(errbuf, "%s: more registers alive at once than the machine has (at instruction %d of %d)", o->f->name, ord[i].s / 2, ni);
                            *err = errbuf;
                            fail = 2;
                            break;
                        }
                        if (nvl == capvl) {
                            capvl = capvl ? 2 * capvl : 64;
                            vl = (int *)realloc(vl, (size_t)capvl * sizeof *vl);
                        }
                        vl[nvl++] = v;
                        continue;
                    }
                    for (q = 0; q < wd; q++)
                        for (x = 0; x < nown[bp + q];) {
                            int u = own[bp + q][x], uw, z;
                            if (!sg_meet(sg + six[u], sct[u], g2, sct[v])) {
                                x++;
                                continue;
                            }
                            uw = width(o->vkind[u]);
                            for (z = 0; z < uw; z++) {
                                int rr = o->phys[u] + z;
                                for (y = 0; y < sct[u]; y++)
                                    bm_put(OCC(rr), sg[six[u] + y].s, sg[six[u] + y].e, 0);
                                for (y = 0; y < nown[rr]; y++)
                                    if (own[rr][y] == u) {
                                        own[rr][y] = own[rr][--nown[rr]];
                                        break;
                                    }
                            }
                            o->phys[u] = -1;
                            if (nvl == capvl) {
                                capvl = capvl ? 2 * capvl : 64;
                                vl = (int *)realloc(vl, (size_t)capvl * sizeof *vl);
                            }
                            vl[nvl++] = u;
                            x = 0;
                        }
                    r = bp;
                }
                for (q = 0; q < wd; q++) {
                    if (g2[sct[v] - 1].e > rlast[r + q])
                        rlast[r + q] = g2[sct[v] - 1].e;
                    if (r + q + 1 > rhi)
                        rhi = r + q + 1;
                    for (j = 0; j < sct[v]; j++)
                        bm_put(OCC(r + q), g2[j].s, g2[j].e, 1);
                    if (nown[r + q] == cown[r + q]) {
                        cown[r + q] = cown[r + q] ? 2 * cown[r + q] : 16;
                        own[r + q] = (int *)realloc(own[r + q], (size_t)cown[r + q] * sizeof(int));
                    }
                    own[r + q][nown[r + q]++] = v;
                }
                if (r + wd > o->nregs)
                    o->nregs = r + wd;
                o->phys[v] = r;
            }
        }
#undef OCC
#undef DN
#undef CANT
#undef PUSH
#undef LST
        free(lst);
        for (i = 0; i < nreg; i++)
            free(own[i]);
        free(own);
        free(nown);
        free(ord);
        free(len);
        free(occ);
        free(map);
        free(end);
        free(sg);
        free(blk);
        free(first);
        free(lab2blk);
        free(in);
        free(lo);
        free(cost);
        free(labpos);
        free(cnd);
        *vict = vl;
        *nvict = nvl;
        if (fail == 2) {
            *nvict = nvl;
            return 0;
        }
        for (i = 0; i < o->npack; i++)
            for (k = 0; k < o->pack[i].n; k++)
                o->phys[o->pack[i].v[k]] = o->phys[o->pack[i].g] >= 0 ? o->phys[o->pack[i].g] + k : -1;
        return nvl == 0;
    }
    /* (a pack is alive while any of its registers is, as the one register that stands for it) */
    for (i = 0; i < o->npack; i++) {
        const struct px_pack *pp = &o->pack[i];
        for (k = 0; k < pp->n; k++)
            if (hi[pp->v[k]] >= 0) {
                EXT(pp->g, lo[pp->v[k]]);
                EXT(pp->g, hi[pp->v[k]]);
                hi[pp->v[k]] = -1;
            }
    }
    ivs = (struct iv *)malloc((size_t)(nv + 1) * sizeof *ivs);
    for (i = 0; i < nv; i++) {
        o->phys[i] = -1;
        if (hi[i] >= 0) {
            ivs[niv].v = i;
            ivs[niv].a = lo[i];
            ivs[niv].b = hi[i];
            niv++;
        }
    }
    qsort(ivs, (size_t)niv, sizeof *ivs, cmp_iv);
    act = (int *)malloc((size_t)(niv + 1) * sizeof(int));
    memset(usedr, 0, sizeof usedr);
    memset(usedp, 0, sizeof usedp);
    usedr[1] = 1; /* (the stack pointer) */
    for (i = 0; i < niv; i++) {
        int v = ivs[i].v, kind = o->vkind[v], r = -1, j;
        /* those that ended before this one begins give their registers back. One that ends at the very
           instruction this begins at may share it only when that instruction reads the one and writes the other,
           which it does when they are not the same register: the instruction reads before it writes. */
        for (j = 0, k = 0; j < nact; j++) {
            int u = ivs[act[j]].v;
            if (ivs[act[j]].b < ivs[i].a || (ivs[act[j]].b == ivs[i].a && may_share(&o->i[ivs[i].a], u, v))) {
                if (o->vkind[u] == PX_R_PRED)
                    usedp[o->phys[u]] = 0;
                else {
                    int q;
                    for (q = 0; q < width(o->vkind[u]); q++)
                        usedr[o->phys[u] + q] = 0;
                }
            } else
                act[k++] = act[j];
        }
        nact = k;
    retry:
        if (kind == PX_R_PRED) {
            for (j = 0; j < NPRED && r < 0; j++)
                if (!usedp[j])
                    r = j;
            if (r >= 0)
                usedp[r] = 1;
        } else if (wide(kind)) {
            int wd = width(kind), q, src = getenv("PX_RA0") ? -1 : copy_of(&o->i[ivs[i].a], v);
            if (wd == 2 && src >= 0 && o->phys[src] >= 0 && width(o->vkind[src]) == 2 && o->phys[src] + 2 <= nreg && !usedr[o->phys[src]] &&
                !usedr[o->phys[src] + 1])
                r = o->phys[src];
            for (j = wd == 4 ? 4 : 2; j + wd <= nreg && r < 0; j += wd) {
                for (q = 0; q < wd && !usedr[j + q]; q++)
                    ;
                if (q == wd)
                    r = j;
            }
            if (r >= 0) {
                for (q = 0; q < wd; q++)
                    usedr[r + q] = 1;
                if (r + wd > o->nregs)
                    o->nregs = r + wd;
            }
        } else {
            /* (a copy of a register that ends here: the same one, and the copy goes) */
            int src = getenv("PX_RA0") ? -1 : copy_of(&o->i[ivs[i].a], v);
            if (src >= 0 && o->phys[src] >= 0 && width(o->vkind[src]) == 1 && o->phys[src] < nreg && !usedr[o->phys[src]])
                r = o->phys[src];
            for (j = 0; j < nreg && r < 0; j++)
                if (!usedr[j])
                    r = j;
            if (r >= 0) {
                usedr[r] = 1;
                if (r + 1 > o->nregs)
                    o->nregs = r + 1;
            }
        }
        if (r < 0) {
            /* None is free. Of the registers alive here that may go to memory (not predicates, not vectors of
               four, not the ones made for a single instruction) the one whose uses are fewest for the length
               it still has goes, this one itself if it is that, and the allocation goes on: all that must go
               are found in one pass. */
            int bj = -1, self;
            double bd = 0;
#define DENS(x) (getenv("PX_RA0") ? -(double)ivs[x].b : cost[ivs[x].v] / (double)(ivs[x].b - ivs[i].a + 1))
            for (j = 0; kind != PX_R_PRED && j < nact; j++) {
                int u = ivs[act[j]].v;
                if (o->vkind[u] == PX_R_PRED || o->vkind[u] == PX_R_B128 || (u < nns && nospill[u]))
                    continue;
                if (bj < 0 || DENS(act[j]) < bd || (DENS(act[j]) == bd && ivs[act[j]].b > ivs[act[bj]].b)) {
                    bj = j;
                    bd = DENS(act[j]);
                }
            }
            if (wide(kind)) {
                /* (a wider one needs registers that follow each other from a multiple of its width: the
                   block that is cheapest to clear) */
                int owner[NREG + 1], p, bp = -1, wd = width(kind), x, y, cant = kind == PX_R_B128 || (v < nns && nospill[v]);
                double pd = 0;
                for (j = 0; j <= NREG; j++)
                    owner[j] = usedr[j] ? -2 : -1;
                for (j = 0; j < nact; j++) {
                    int u = ivs[act[j]].v, q;
                    if (o->vkind[u] == PX_R_PRED)
                        continue;
                    for (q = 0; q < width(o->vkind[u]); q++)
                        owner[o->phys[u] + q] = o->vkind[u] == PX_R_B128 || (u < nns && nospill[u]) ? -2 : j;
                }
                for (p = wd == 4 ? 4 : 2; p + wd <= nreg; p += wd) {
                    double d = 0;
                    for (x = 0; x < wd && owner[p + x] != -2; x++) {
                        for (y = 0; y < x && owner[p + y] != owner[p + x]; y++)
                            ;
                        if (owner[p + x] >= 0 && y == x)
                            d += DENS(act[owner[p + x]]);
                    }
                    if (x == wd && (bp < 0 || d < pd)) {
                        bp = p;
                        pd = d;
                    }
                }
                if (bp >= 0 && (cant || pd <= DENS(i))) {
                    /* (by register: taking one out of the active ones renumbers them) */
                    int uu[4], nu = 0;
                    for (x = 0; x < wd; x++)
                        if (owner[bp + x] >= 0) {
                            int u = ivs[act[owner[bp + x]]].v;
                            for (y = 0; y < nu && uu[y] != u; y++)
                                ;
                            if (y == nu)
                                uu[nu++] = u;
                        }
                    for (x = 0; x < nu; x++) {
                        int q;
                        for (j = 0; j < nact && ivs[act[j]].v != uu[x]; j++)
                            ;
                        if (nvl == capvl) {
                            capvl = capvl ? 2 * capvl : 64;
                            vl = (int *)realloc(vl, (size_t)capvl * sizeof *vl);
                        }
                        vl[nvl++] = uu[x];
                        for (q = 0; q < width(o->vkind[uu[x]]); q++)
                            usedr[o->phys[uu[x]] + q] = 0;
                        o->phys[uu[x]] = -1;
                        act[j] = act[--nact];
                    }
                    goto retry;
                }
                if (bp >= 0)
                    bj = -1; /* (this one itself is the cheapest) */
            }
            self = kind != PX_R_PRED && kind != PX_R_B128 && !(v < nns && nospill[v]) && (bj < 0 || DENS(i) < bd);
            if (bj < 0 && !self) {
                sprintf(errbuf, "%s: more %s alive at once than the machine has (at instruction %d of %d)", o->f->name,
                        kind == PX_R_PRED ? "predicates" : "registers", ivs[i].a, ni);
                *err = errbuf;
                free(blk);
                free(first);
                free(lab2blk);
                free(in);
                free(lo);
                free(ivs);
                free(act);
                free(cost);
                free(labpos);
                free(cnd);
                *vict = vl;
                *nvict = nvl;
                return 0;
            }
            if (nvl == capvl) {
                capvl = capvl ? 2 * capvl : 64;
                vl = (int *)realloc(vl, (size_t)capvl * sizeof *vl);
            }
            if (self) {
                vl[nvl++] = v;
                continue;
            } else {
                int u = ivs[act[bj]].v, q;
                vl[nvl++] = u;
                for (q = 0; q < width(o->vkind[u]); q++)
                    usedr[o->phys[u] + q] = 0;
                o->phys[u] = -1;
                act[bj] = act[--nact];
                goto retry;
            }
        }
        o->phys[v] = r;
        act[nact++] = i;
    }
    free(blk);
    free(first);
    free(lab2blk);
    free(in);
    free(lo);
    free(ivs);
    free(act);
    free(cost);
    free(labpos);
    free(cnd);
    for (i = 0; i < o->npack; i++)
        for (k = 0; k < o->pack[i].n; k++)
            o->phys[o->pack[i].v[k]] = o->phys[o->pack[i].g] >= 0 ? o->phys[o->pack[i].g] + k : -1;
    *vict = vl;
    *nvict = nvl;
    return nvl == 0;
}

static int newvreg(struct px_mfunc *o, int kind, int *capv)
{
    if (o->nv >= *capv) {
        *capv = o->nv * 2 + 256;
        o->vkind = (unsigned char *)realloc(o->vkind, (size_t)*capv);
    }
    o->vkind[o->nv] = (unsigned char)kind;
    return o->nv++;
}

/* Where the threads of a warp come together again. A branch that the threads of a warp take differently leaves
 * them running apart, each group by itself, until something brings them together: slower by the number of
 * groups, and wrong for what a warp does as one (a matrix product, LDSM). So, as ptxas does:
 *
 *      BSSY.RECONVERGENT Bn, after      before the paths part: the threads here are noted in Bn
 *      ...
 *   pad: BSYNC.RECONVERGENT Bn          where they meet: waits for all the threads noted
 *   after:
 *
 * A region is a block b with two ways on, or the head of a loop, and the nearest block j every path from b
 * comes to (its immediate postdominator), when everything between is reached only through b. For a loop the
 * BSSY stands before the head, where the loop is entered. Every way into j from the region goes to the pad
 * instead; regions inside one another take B0, B1, ... (those deeper than NBREG are left out: their threads
 * meet at the next region out). PX_NOSYNC: none of this. */
#define NBREG 8
#define SW(n) (((size_t)(n) + 63) / 64)
#define SBIT(p, i) ((p)[(i) >> 6] >> ((i) & 63) & 1UL)
#define SSET(p, i) ((p)[(i) >> 6] |= 1UL << ((i) & 63))

struct sy {
    struct px_mfunc *o;
    int nb, nr;
    int *bs, *be, *s0, *s1, *lab2blk, *regof;
    int *rb, *rj, *rcyc, *rdepth, *rpad, *rafter, *rpre, *ralive;
    unsigned long *rows; /* of each region: its blocks */
    size_t w;
    struct px_minsn *out;
    int nout, capout;
};

static struct px_minsn *sy_new(struct sy *y, const char *text, int stmt)
{
    struct px_minsn *m;
    if (y->nout == y->capout) {
        y->capout = y->capout ? 2 * y->capout : 1024;
        y->out = (struct px_minsn *)realloc(y->out, (size_t)y->capout * sizeof *y->out);
    }
    m = &y->out[y->nout++];
    memset(m, 0, sizeof *m);
    strcpy(m->text, text);
    m->label = m->target = m->guard = -1;
    m->stmt = stmt;
    return m;
}

/* where a way from block u into block j goes now (x: a region not to be counted, or -1) */
static int sy_dest(const struct sy *y, int u, int j, int x)
{
    int r, best = -1;
    for (r = 0; r < y->nr; r++)
        if (y->ralive[r] && y->rj[r] == j && r != x && SBIT(y->rows + (size_t)r * y->w, u) && (best < 0 || y->rdepth[r] > y->rdepth[best]))
            best = r;
    if (best >= 0)
        return y->rpad[best];
    r = y->regof[j];
    if (r >= 0 && y->ralive[r] && y->rcyc[r] && !SBIT(y->rows + (size_t)r * y->w, u))
        return y->rpre[r];
    return y->o->i[y->bs[j]].label;
}

static void sync_points(struct px_mfunc *o)
{
    struct sy y;
    int ni = o->ni, nb = 0, i, b, r, X, changed, *stack, *cnt, *order, nsame = 0, ndup = 0;
    unsigned long *dom, *pd, *tmp;
    unsigned char *syu = getenv("PX_SYNCALL") ? 0 : uniform(o);
    size_t w, k;
    if (getenv("PX_NOSYNC") || ni < 2)
        return;
    memset(&y, 0, sizeof y);
    y.o = o;
    y.bs = (int *)malloc((size_t)ni * sizeof(int));
    y.be = (int *)malloc((size_t)ni * sizeof(int));
    y.lab2blk = (int *)malloc(((size_t)o->nlab + 1) * sizeof(int));
    for (i = 0; i < o->nlab; i++)
        y.lab2blk[i] = -1;
    for (i = 0; i < ni; i++) {
        if (i == 0 || o->i[i].label >= 0 || ends_block(&o->i[i - 1])) {
            if (nb)
                y.be[nb - 1] = i - 1;
            y.bs[nb++] = i;
        }
        if (o->i[i].label >= 0 && o->i[i].label < o->nlab)
            y.lab2blk[o->i[i].label] = nb - 1;
    }
    y.be[nb - 1] = ni - 1;
    y.nb = nb;
    X = nb;
    y.s0 = (int *)malloc((size_t)nb * sizeof(int));
    y.s1 = (int *)malloc((size_t)nb * sizeof(int));
    y.regof = (int *)malloc((size_t)nb * sizeof(int));
    y.rb = (int *)malloc((size_t)nb * 8 * sizeof(int));
    y.rj = y.rb + nb, y.rcyc = y.rb + 2 * nb, y.rdepth = y.rb + 3 * nb, y.rpad = y.rb + 4 * nb, y.rafter = y.rb + 5 * nb;
    y.rpre = y.rb + 6 * nb, y.ralive = y.rb + 7 * nb;
    stack = (int *)malloc((size_t)nb * 3 * sizeof(int));
    cnt = stack + nb, order = stack + 2 * nb;
    y.w = w = SW(nb + 1);
    dom = (unsigned long *)malloc((size_t)(nb + 1) * w * 3 * sizeof *dom);
    pd = dom + (size_t)(nb + 1) * w, tmp = pd + (size_t)(nb + 1) * w;
    y.rows = 0;
    for (b = 0; b < nb; b++) {
        const struct px_minsn *l = &o->i[y.be[b]];
        int nx = b + 1 < nb ? b + 1 : X;
        y.s1[b] = -1;
        y.regof[b] = -1;
        if (l->target >= 0) {
            if (l->target >= o->nlab || y.lab2blk[l->target] < 0)
                goto done;
            y.s0[b] = y.lab2blk[l->target];
            if (l->guard >= 0 || l->fall)
                y.s1[b] = nx;
        } else if (!strcmp(l->text, "EXIT")) {
            y.s0[b] = X;
            if (l->guard >= 0)
                y.s1[b] = nx;
        } else
            y.s0[b] = nx;
        if (y.s1[b] == y.s0[b])
            y.s1[b] = -1;
    }
    /* what every path to a block passes (dom), and every path from it (pd) */
    memset(dom, 0xff, (size_t)(nb + 1) * w * 2 * sizeof *dom);
    memset(dom, 0, w * sizeof *dom);
    SSET(dom, 0);
    memset(pd + (size_t)X * w, 0, w * sizeof *pd);
    SSET(pd + (size_t)X * w, X);
    do {
        changed = 0;
        memset(tmp, 0xff, (size_t)(nb + 1) * w * sizeof *tmp);
        for (b = 0; b < nb; b++) {
            int s[2], q;
            s[0] = y.s0[b], s[1] = y.s1[b];
            for (q = 0; q < 2; q++)
                if (s[q] >= 0)
                    for (k = 0; k < w; k++)
                        tmp[(size_t)s[q] * w + k] &= dom[(size_t)b * w + k];
        }
        for (b = 1; b < nb; b++) {
            SSET(tmp + (size_t)b * w, b);
            if (memcmp(tmp + (size_t)b * w, dom + (size_t)b * w, w * sizeof *dom)) {
                memcpy(dom + (size_t)b * w, tmp + (size_t)b * w, w * sizeof *dom);
                changed = 1;
            }
        }
    } while (changed);
    do {
        changed = 0;
        for (b = nb - 1; b >= 0; b--) {
            unsigned long *t = tmp, *p = pd + (size_t)b * w;
            memcpy(t, pd + (size_t)y.s0[b] * w, w * sizeof *t);
            if (y.s1[b] >= 0)
                for (k = 0; k < w; k++)
                    t[k] &= pd[(size_t)y.s1[b] * w + k];
            SSET(t, b);
            if (memcmp(t, p, w * sizeof *t)) {
                memcpy(p, t, w * sizeof *t);
                changed = 1;
            }
        }
    } while (changed);
    for (b = 0; b <= nb; b++) {
        int c = 0;
        for (i = 0; i <= nb; i++)
            c += (int)SBIT(pd + (size_t)b * w, i);
        cnt[b] = c;
    }
    /* the regions */
    y.rows = (unsigned long *)calloc((size_t)nb * w + 1, sizeof *y.rows);
    for (b = 0; b < nb; b++) {
        const struct px_minsn *l = &o->i[y.be[b]];
        unsigned long *row = y.rows + (size_t)y.nr * w;
        int j = -1, sp = 0, cyc = 0, ok = 1, two = y.s1[b] >= 0 && strncmp(l->text, "WARPSYNC", 8);
        if (!two && o->i[y.bs[b]].label < 0)
            continue;
        for (i = 0; i < nb; i++)
            if (i != b && SBIT(pd + (size_t)b * w, i) && cnt[i] == cnt[b] - 1)
                j = i;
        if (j < 0 || o->i[y.bs[j]].label < 0) {
            if (two && getenv("PX_SYNCLOG"))
                fprintf(stderr, "sync: block %d (statement %d, %s): %s\n", b, l->stmt, l->text, j < 0 ? "no block all its paths come to" : "its join has no label");
            continue;
        }
        memset(row, 0, w * sizeof *row);
        SSET(row, b);
        stack[sp++] = b;
        while (sp && ok) {
            int u = stack[--sp], s[2], q;
            s[0] = y.s0[u], s[1] = y.s1[u];
            for (q = 0; q < 2 && ok; q++) {
                int v = s[q];
                if (v < 0 || v == j)
                    continue;
                if (v == b) {
                    cyc = 1;
                    continue;
                }
                if (v == X || !SBIT(dom + (size_t)v * w, b))
                    ok = 0;
                else if (!SBIT(row, v)) {
                    SSET(row, v);
                    stack[sp++] = v;
                }
            }
        }
        if (!ok || (!two && !cyc) || (cyc && o->i[y.bs[b]].label < 0)) {
            if (two && getenv("PX_SYNCLOG"))
                fprintf(stderr, "sync: block %d (statement %d, %s): between it and block %d something is reached from elsewhere\n", b, l->stmt, l->text, j);
            continue;
        }
        /* (a branch on what is the same in every thread parts nobody: no region of its own. The predicate is
           such if its last write in the block, or its one write, only computes from registers that hold one
           value in every thread at all times. PX_SYNCALL: a region all the same) */
        if (two && !cyc && l->guard >= 0 && syu) {
            int g = l->guard, same = 0, q, x;
            for (q = y.be[b] - 1; q >= y.bs[b]; q--) {
                const struct px_minsn *d = &o->i[q];
                int wr = 0;
                for (x = 0; x < d->nop; x++)
                    if (d->op[x].def && d->op[x].v == g)
                        wr = 1;
                if (!wr)
                    continue;
                same = ur_pure(d) && d->op[0].v == g;
                for (x = 1; x < d->nop && same; x++)
                    if (d->op[x].def || !syu[d->op[x].v])
                        same = 0;
                break;
            }
            if (q < y.bs[b])
                same = syu[g];
            if (same) {
                nsame++;
                continue;
            }
        }
        y.regof[b] = y.nr;
        y.rb[y.nr] = b;
        y.rj[y.nr] = j;
        y.rcyc[y.nr] = cyc;
        y.nr++;
    }
    if (getenv("PX_SYNCLOG"))
        fprintf(stderr, "sync: %d regions, %d branches on what is the same in every thread\n", y.nr, nsame);
    if (!y.nr)
        goto done;
    /* A region inside another that ends where it ends needs no BSSY of its own: its threads meet at the
       outer one's BSYNC, which is the same place (PX_SYNCDUP: each has its own - 241 regions in the fp4
       wgrad kernel where ptxas has 87, and a chain of BSYNC at many a join). */
    for (r = 0; r < y.nr; r++) {
        int a;
        y.ralive[r] = 1;
        for (a = 0; a < y.nr && !getenv("PX_SYNCDUP"); a++)
            if (a != r && y.rj[a] == y.rj[r] && SBIT(y.rows + (size_t)a * w, y.rb[r]) && (!SBIT(y.rows + (size_t)r * w, y.rb[a]) || a < r)) {
                y.ralive[r] = 0;
                ndup++;
                break;
            }
    }
    if (getenv("PX_SYNCLOG"))
        fprintf(stderr, "sync: %d regions end where one around them ends\n", ndup);
    for (r = 0; r < y.nr; r++) {
        int a, d = 0;
        if (!y.ralive[r]) {
            y.rdepth[r] = 0;
            y.rpad[r] = y.rafter[r] = y.rpre[r] = -1;
            continue;
        }
        for (a = 0; a < y.nr; a++)
            d += a != r && y.ralive[a] && SBIT(y.rows + (size_t)a * w, y.rb[r]);
        y.rdepth[r] = d;
        y.ralive[r] = d < NBREG;
        y.rpad[r] = o->nlab++;
        y.rafter[r] = o->nlab++;
        y.rpre[r] = o->nlab++;
    }
    /* the instructions again */
    for (b = 0; b < nb; b++) {
        char line[80];
        int no = 0, j = b, lab = o->i[y.bs[b]].label, q;
        for (r = 0; r < y.nr; r++)
            if (y.ralive[r] && y.rj[r] == j) {
                /* (the pads of this block, the deepest region's first) */
                for (q = no++; q > 0 && y.rdepth[order[q - 1]] < y.rdepth[r]; q--)
                    order[q] = order[q - 1];
                order[q] = r;
            }
        r = y.regof[b];
        if (no || (r >= 0 && y.ralive[r] && y.rcyc[r])) {
            int pre = r >= 0 && y.ralive[r] && y.rcyc[r], first = no ? y.rpad[order[0]] : y.rpre[r];
            if (b > 0 && (y.s0[b - 1] == b || y.s1[b - 1] == b)) {
                const struct px_minsn *pl = &o->i[y.be[b - 1]];
                int falls = !(pl->target >= 0 && pl->guard < 0 && !pl->fall) && !(!strcmp(pl->text, "EXIT") && pl->guard < 0);
                int d = sy_dest(&y, b - 1, b, -1);
                if (falls && d != first)
                    sy_new(&y, "BRA", o->i[y.bs[b]].stmt)->target = d;
            }
            for (q = 0; q < no; q++) {
                int x = order[q], d = sy_dest(&y, y.rb[x], j, x), next = q + 1 < no ? y.rpad[order[q + 1]] : pre ? y.rpre[r] : lab;
                sy_new(&y, "", o->i[y.bs[b]].stmt)->label = y.rpad[x];
                sprintf(line, "BSYNC.RECONVERGENT B%d", y.rdepth[x]);
                sy_new(&y, line, o->i[y.bs[b]].stmt);
                sy_new(&y, "", o->i[y.bs[b]].stmt)->label = y.rafter[x];
                if (d != next)
                    sy_new(&y, "BRA", o->i[y.bs[b]].stmt)->target = d;
            }
            if (pre) {
                struct px_minsn *m;
                sy_new(&y, "", o->i[y.bs[b]].stmt)->label = y.rpre[r];
                sprintf(line, "BSSY.RECONVERGENT B%d,", y.rdepth[r]);
                m = sy_new(&y, line, o->i[y.bs[b]].stmt);
                m->target = y.rafter[r];
                m->fall = 1;
            }
        }
        for (i = y.bs[b]; i <= y.be[b]; i++) {
            struct px_minsn *m;
            if (i == y.be[b] && r >= 0 && y.ralive[r] && !y.rcyc[r]) {
                sprintf(line, "BSSY.RECONVERGENT B%d,", y.rdepth[r]);
                m = sy_new(&y, line, o->i[i].stmt);
                m->target = y.rafter[r];
                m->fall = 1;
            }
            m = sy_new(&y, "", 0);
            *m = o->i[i];
            if (m->target >= 0 && strncmp(m->text, "WARPSYNC", 8))
                m->target = sy_dest(&y, b, y.lab2blk[m->target], -1);
        }
    }
    free(o->i);
    o->i = y.out;
    o->ni = y.nout;
done:
    free(y.bs);
    free(y.be);
    free(y.lab2blk);
    free(y.s0);
    free(y.s1);
    free(y.regof);
    free(y.rb);
    free(stack);
    free(dom);
    free(y.rows);
    free(syu);
}

static void ra_check(const struct px_mfunc *o);
static int ra_run(struct px_mfunc *o, const char **err, int ncache)
{
    unsigned char *nospill = 0;
    int nns = 0, *vict = 0, nvict, round, capv = 0;
    long *slot = 0; /* of a register in memory: its place from R1, else -1 */
    long top = o->frame;
    unsigned char *unif;
    long *b0;
    int nunif, nextur = UR_FIRST;
    o->phys = 0;
    sync_points(o);
    unif = uniform(o);
    b0 = bank0(o);
    nunif = o->nv;
    /* (the register of a pack stays out of the frame, and so do the pack's own) */
    nns = o->nv;
    nospill = (unsigned char *)calloc((size_t)nns + 1, 1);
    for (round = 0; round < o->npack; round++)
        nospill[o->pack[round].g] = 1;
    for (round = 0; round < 40000; round++) {
        struct px_minsn *ni;
        int i, k, n = 0, x, nv0 = o->nv;
        /* Of the values in the frame, the last few that this straight line loaded or stored and the
           registers they are in: read again from there (cv the value, ct its register; the oldest goes). */
        int cv[16], ct[16], nc = 0;
        free(vict);
        if (ra_try(o, err, nospill, nns, &vict, &nvict)) {
            /* copies of a register to itself go */
            int j, n2 = 0;
            if (getenv("PX_DBGODD"))
                for (j = 0; j < o->ni; j++) {
                    int q_;
                    for (q_ = 0; q_ < o->i[j].nop; q_++) {
                        int v_ = o->i[j].op[q_].v;
                        if (width(o->vkind[v_]) >= 2 && o->vkind[v_] != PX_R_PRED && (o->phys[v_] % 2 || o->phys[v_] < 2))
                            fprintf(stderr, "odd: insn %d op %d v%d kind %d phys %d: %s\n", j, q_, v_, o->vkind[v_], o->phys[v_], o->i[j].text);
                    }
                }
            for (j = 0; j < o->ni; j++) {
                const struct px_minsn *mi = &o->i[j];
                int src = mi->nop == 2 ? copy_of(mi, mi->op[0].v) : -1;
                if (src >= 0 && o->phys[src] >= 0 && o->phys[src] == o->phys[mi->op[0].v] && width(o->vkind[src]) == width(o->vkind[mi->op[0].v]) &&
                    o->vkind[src] != PX_R_PRED && mi->label < 0 && mi->target < 0)
                    continue;
                /* (and of 32 bits to themselves, halves of wider registers too) */
                if (mi->nop == 2 && !strcmp(mi->text, "MOV \1" "0, \1" "1") && mi->guard < 0 && mi->label < 0 && mi->target < 0 && mi->op[0].def &&
                    !mi->op[1].def && o->vkind[mi->op[0].v] != PX_R_PRED && o->vkind[mi->op[1].v] != PX_R_PRED &&
                    o->phys[mi->op[0].v] >= 0 && o->phys[mi->op[0].v] + mi->op[0].half == o->phys[mi->op[1].v] + mi->op[1].half)
                    continue;
                o->i[n2++] = *mi;
            }
            o->ni = n2;
            if (getenv("PX_NOPS")) {
                /* (a NOP after every instruction: the time it adds counts the instructions that run) */
                struct px_minsn *w = (struct px_minsn *)malloc(((size_t)n2 * 2 + 1 + 70000) * sizeof *w);
                int n3 = 0, nfo = 0;
                for (j = 0; j < n2; j++) {
                    w[n3++] = o->i[j];
                    /* (PX_NOPS=a-b: only after the instructions of the statements on lines a to b) */
                    /* (PX_NOPF: only in front of what reads or writes the frame - behind a load the NOP's
                       cycle is one the next instruction waits anyway) */
                    if (getenv("PX_NOPF")) {
                        /* (PX_NOPF=a-b: only the frame operations a to b - 1 of the kernel, counted from 0;
                           PX_NOPK: so many NOPs for one) */
                        const char *fr = getenv("PX_NOPF");
                        int kx, kn = getenv("PX_NOPK") ? atoi(getenv("PX_NOPK")) : 1;
                        /* (PX_NOPB=text: in front of the instructions that begin so instead, or of those under
                           a guard that branch for "@"; PX_NOPBRA: a branch to the NOP for the first NOP) */
                        const char *pb = getenv("PX_NOPB");
                        if (j + 1 >= n2)
                            continue;
                        if (pb ? (pb[0] == '@' ? !(o->i[j + 1].guard >= 0 && o->i[j + 1].target >= 0) : strncmp(o->i[j + 1].text, pb, strlen(pb)) != 0)
                               : (strncmp(o->i[j + 1].text, "LDL", 3) && strncmp(o->i[j + 1].text, "STL", 3)))
                            continue;
                        /* (PX_NOPS=a-b with it: only in front of the statements on lines a to b) */
                        if (strchr(getenv("PX_NOPS"), '-') &&
                            !(o->i[j + 1].stmt >= 0 && o->i[j + 1].stmt < o->f->nst && o->f->st[o->i[j + 1].stmt].line >= atol(getenv("PX_NOPS")) &&
                              o->f->st[o->i[j + 1].stmt].line <= atol(strchr(getenv("PX_NOPS"), '-') + 1)))
                            continue;
                        nfo++;
                        if (strchr(fr, '-') && (nfo - 1 < atoi(fr) || nfo - 1 >= atoi(strchr(fr, '-') + 1)))
                            continue;
                        if (getenv("PX_NOPLOG"))
                            fprintf(stderr, "frame op %d line %ld: %s\n", nfo - 1, o->i[j + 1].stmt >= 0 && o->i[j + 1].stmt < o->f->nst ? o->f->st[o->i[j + 1].stmt].line : -1L, o->i[j + 1].text);
                        for (kx = 0; kx < kn && n3 < n2 + j + 69000; kx++) {
                            memset(&w[n3], 0, sizeof *w);
                            strcpy(w[n3].text, "NOP");
                            w[n3].guard = w[n3].label = w[n3].target = -1;
                            w[n3].stmt = o->i[j].stmt;
                            /* (PX_NOPSY: an empty region, BSSY to the BSYNC behind it, for the two) */
                            if (getenv("PX_NOPSY") && kx == 0 && kn > 1) {
                                strcpy(w[n3].text, "BSSY.RECONVERGENT B6,");
                                w[n3].target = o->nlab;
                                n3++;
                                memset(&w[n3], 0, sizeof *w);
                                strcpy(w[n3].text, "BSYNC.RECONVERGENT B6");
                                w[n3].guard = w[n3].target = -1;
                                w[n3].label = o->nlab++;
                                w[n3].stmt = o->i[j].stmt;
                                n3++;
                                kx++;
                                continue;
                            }
                            if (getenv("PX_NOPBRA") && kx == 0 && kn > 1) {
                                strcpy(w[n3].text, "BRA");
                                w[n3].target = o->nlab;
                                n3++;
                                memset(&w[n3], 0, sizeof *w);
                                strcpy(w[n3].text, "NOP");
                                w[n3].guard = w[n3].target = -1;
                                w[n3].label = o->nlab++;
                                w[n3].stmt = o->i[j].stmt;
                                n3++;
                                kx++;
                                continue;
                            }
                            /* (PX_NOPDUP: the frame operation itself once more, where it has no label) */
                            if (getenv("PX_NOPDUP") && o->i[j + 1].label < 0 && (getenv("PX_NOPDUP")[0] == '2' || !strncmp(o->i[j + 1].text, "LDL", 3)))
                                w[n3] = o->i[j + 1];
                            n3++;
                        }
                        continue;
                    }
                    if (o->i[j].text[0] && (!strchr(getenv("PX_NOPS"), '-') ||
                                            (o->i[j].stmt >= 0 && o->i[j].stmt < o->f->nst && o->f->st[o->i[j].stmt].line >= atol(getenv("PX_NOPS")) &&
                                             o->f->st[o->i[j].stmt].line <= atol(strchr(getenv("PX_NOPS"), '-') + 1)))) {
                        memset(&w[n3], 0, sizeof *w);
                        strcpy(w[n3].text, "NOP");
                        w[n3].guard = w[n3].label = w[n3].target = -1;
                        w[n3].stmt = o->i[j].stmt;
                        n3++;
                    }
                }
                free(o->i);
                o->i = w;
                o->ni = n3;
            }
            if (getenv("PX_LINELOG")) /* (of each instruction, in the order they are written: its statement's line) */
                for (j = 0; j < o->ni; j++)
                    if (o->i[j].text[0])
                        fprintf(stderr, "L %ld %.12s\n", o->i[j].stmt >= 0 && o->i[j].stmt < o->f->nst ? o->f->st[o->i[j].stmt].line : -1L, o->i[j].text);
            o->frame = (top + 15) / 16 * 16;
            if (getenv("PX_RACHECK"))
                ra_check(o);
            free(b0);
            free(unif);
            free(nospill);
            free(slot);
            free(vict);
            return 1;
        }
        if (!nvict)
            break;
        slot = (long *)realloc(slot, (size_t)(nv0 + 1) * sizeof *slot);
        for (i = 0; i < nv0; i++)
            slot[i] = -1;
        for (x = 0; x < nvict; x++) {
            long sz = width(o->vkind[vict[x]]) * 4;
            if (!getenv("PX_NOLDCR") && vict[x] < nunif && b0[vict[x]] >= 0) {
                slot[vict[x]] = LDC_BASE + b0[vict[x]];
                continue;
            }
            /* (a pair of them begins at an even one, as ptxas's all do: an odd one is no instruction) */
            if (!getenv("PX_NOUR") && vict[x] < nunif && unif[vict[x]] && nextur + (wide(o->vkind[vict[x]]) ? (nextur & 1) + 1 : 0) <= UR_LAST) {
                if (wide(o->vkind[vict[x]]))
                    nextur += nextur & 1;
                slot[vict[x]] = UR_BASE + 4 * nextur;
                nextur += width(o->vkind[vict[x]]);
                continue;
            }
            top = (top + sz - 1) / sz * sz;
            slot[vict[x]] = top;
            top += sz;
        }
        if (getenv("PX_URLOG")) {
            int nu_ = 0, nf_ = 0, nuf = 0;
            for (x = 0; x < nvict; x++) {
                if (slot[vict[x]] >= UR_BASE) nu_++; else { nf_++; if (vict[x] < nunif && unif[vict[x]]) nuf++; }
            }
            fprintf(stderr, "round %d: %d victims: %d to uniform registers, %d to the frame (%d of them uniform); next UR%d\n", round, nvict, nu_, nf_, nuf, nextur);
        }
        if (getenv("PX_SPILLLOG")) /* (what goes to the frame: its first writer, the writes and reads) */
            for (x = 0; x < nvict; x++) {
                int nd_ = 0, nu_ = 0, fd = -1, q;
                for (i = 0; i < o->ni; i++)
                    for (q = 0; q < o->i[i].nop; q++)
                        if (o->i[i].op[q].v == vict[x]) {
                            if (o->i[i].op[q].def) {
                                nd_++;
                                if (fd < 0)
                                    fd = i;
                            } else
                                nu_++;
                        }
                fprintf(stderr, "spill v%d %d defs %d uses first %d: %.40s\n", vict[x], nd_, nu_, fd, fd >= 0 ? o->i[fd].text : "");
            }
        /* every instruction that names one: a register of its own, loaded before and stored after */
        ni = (struct px_minsn *)malloc(((size_t)o->ni * 3 + 16) * sizeof *ni);
        nc = 0;
        for (i = 0; i < o->ni; i++) {
            struct px_minsn cur = o->i[i];
            int nafter = 0, done[PX_MAXOPS], nd = 0;
            struct px_minsn post[PX_MAXOPS];
            if (cur.label >= 0)
                nc = 0;
            /* (a MOV to or from one of them, a half of it too, is the store or the load itself: of the 32 bits
               it moves, at their place in the slot) */
            if (!getenv("PX_RA0") && cur.guard < 0 && cur.label < 0 && cur.target < 0 && cur.nop >= 1 && cur.nop <= 2 && cur.op[0].def &&
                o->vkind[cur.op[0].v] != PX_R_PRED &&
                (!strncmp(cur.text, "MOV \1" "0, ", 8) || !strcmp(cur.text, "MOV.64 \1" "0, \1" "1")) &&
                (cur.nop == 1 ? !strchr(cur.text + 6, '\1') : !strcmp(strchr(cur.text, ',') + 2, "\1" "1") && !cur.op[1].def && o->vkind[cur.op[1].v] != PX_R_PRED)) {
                int all = cur.text[3] == '.', d = cur.op[0].v, sv = cur.nop == 2 ? cur.op[1].v : -1;
                int dv = d < nv0 && slot[d] >= 0, ss = sv >= 0 && sv < nv0 && slot[sv] >= 0, cs = -1;
                const char *w6 = all ? ".64" : "";
                for (k = 0; ss && k < nc; k++)
                    if (cv[k] == sv)
                        cs = k;
                if (cs >= 0 && !dv)
                    ss = 0; /* (it is in a register: the copy stays, from there) */
                if ((dv || ss) && (!all || (width(o->vkind[d]) == 2 && width(o->vkind[sv]) == 2 && !cur.op[0].half && !cur.op[1].half))) {
                    struct px_mop src;
                    struct px_minsn *m;
                    long at;
                    memset(&src, 0, sizeof src);
                    if (ss && cs >= 0) {
                        src = cur.op[1];
                        src.v = ct[cs];
                    } else if (ss) { /* the load: into the copy's own register, or one for the store */
                        at = slot[sv] + 4 * cur.op[1].half;
                        m = &ni[n++];
                        memset(m, 0, sizeof *m);
                        if (at)
                            sprintf(m->text, "LDL%s \1%d, [R1+0x%lx]", w6, 0, at);
                        else
                            sprintf(m->text, "LDL%s \1%d, [R1]", w6, 0);
                        if (dv) {
                            m->op[0].v = newvreg(o, all ? PX_R_B64 : PX_R_B32, &capv);
                            m->op[0].def = 1;
                        } else {
                            m->op[0] = cur.op[0];
                            if (!all && wide(o->vkind[d]) && cur.op[0].def == 1)
                                m->op[0].def = 3;
                        }
                        src = m->op[0];
                        src.def = 0;
                        m->nop = 1;
                        m->guard = m->label = m->target = -1;
                        m->stmt = cur.stmt;
                    } else if (sv >= 0)
                        src = cur.op[1];
                    else { /* (a constant: into a register first) */
                        m = &ni[n++];
                        *m = cur;
                        m->op[0].v = newvreg(o, PX_R_B32, &capv);
                        m->op[0].def = 1;
                        m->op[0].half = 0;
                        src = m->op[0];
                        src.def = 0;
                    }
                    if (dv) {
                        at = slot[d] + 4 * cur.op[0].half;
                        m = &ni[n++];
                        memset(m, 0, sizeof *m);
                        if (at)
                            sprintf(m->text, "STL%s [R1+0x%lx], \1%d", w6, at, 0);
                        else
                            sprintf(m->text, "STL%s [R1], \1%d", w6, 0);
                        m->op[0] = src;
                        m->nop = 1;
                        m->guard = m->label = m->target = -1;
                        m->stmt = cur.stmt;
                        for (k = 0; k < nc; k++)
                            if (cv[k] == d) {
                                cv[k] = cv[nc - 1];
                                ct[k] = ct[--nc];
                                break;
                            }
                    }
                    continue;
                }
            }
            for (k = 0; k < cur.nop; k++) {
                int v = cur.op[k].v, q, rd = 0, wr = 0, t, wd64;
                if (v >= nv0 || slot[v] < 0)
                    continue;
                for (q = 0; q < nd && done[q] != v; q++)
                    ;
                if (q < nd)
                    continue;
                done[nd++] = v;
                wd64 = wide(o->vkind[v]);
                for (q = 0; q < cur.nop; q++)
                    if (cur.op[q].v == v) {
                        if (cur.op[q].def) {
                            wr = 1;
                            if (cur.guard >= 0 || cur.op[q].def == 3 || (cur.op[q].def == 1 && wd64 && (cur.op[q].half || !strncmp(cur.text, "MOV \1", 5))))
                                rd = 1;
                        } else
                            rd = 1;
                    }
                {
                    int ci = -1;
                    for (q = 0; q < nc; q++)
                        if (cv[q] == v)
                            ci = q;
                    if (rd && ci >= 0) {
                        t = ct[ci];
                        rd = 0;
                    } else
                        t = newvreg(o, o->vkind[v], &capv);
                    if (ci >= 0) {
                        memmove(cv + ci, cv + ci + 1, (size_t)(nc - ci - 1) * sizeof *cv);
                        memmove(ct + ci, ct + ci + 1, (size_t)(nc - ci - 1) * sizeof *ct);
                        nc--;
                    }
                    if (ncache > 0) {
                        if (nc == ncache) {
                            memmove(cv, cv + 1, (size_t)(nc - 1) * sizeof *cv);
                            memmove(ct, ct + 1, (size_t)(nc - 1) * sizeof *ct);
                            nc--;
                        }
                        cv[nc] = v;
                        ct[nc++] = t;
                    }
                }
                for (q = 0; q < cur.nop; q++)
                    if (cur.op[q].v == v)
                        cur.op[q].v = t;
                if (rd) {
                    struct px_minsn *m = &ni[n++];
                    memset(m, 0, sizeof *m);
                    sprintf(m->text, "LDL%s \1%d, [R1+0x%lx]", wd64 ? ".64" : "", 0, slot[v]);
                    if (!slot[v])
                        sprintf(m->text, "LDL%s \1%d, [R1]", wd64 ? ".64" : "", 0);
                    m->op[0].v = t;
                    m->op[0].def = 1;
                    m->nop = 1;
                    m->guard = m->label = m->target = -1;
                    m->stmt = cur.stmt;
                }
                if (wr) {
                    struct px_minsn *m = &post[nafter++];
                    memset(m, 0, sizeof *m);
                    sprintf(m->text, "STL%s [R1+0x%lx], \1%d", wd64 ? ".64" : "", slot[v], 0);
                    if (!slot[v])
                        sprintf(m->text, "STL%s [R1], \1%d", wd64 ? ".64" : "", 0);
                    m->op[0].v = t;
                    m->nop = 1;
                    m->guard = m->label = m->target = -1;
                    m->stmt = cur.stmt;
                }
            }
            ni[n++] = cur;
            for (k = 0; k < nafter; k++)
                ni[n++] = post[k];
            if (cur.target >= 0)
                nc = 0;
        }
        n = ur_rewrite(&ni, n);
        free(o->i);
        o->i = ni;
        o->ni = n;
        /* (the new registers live for one instruction: they stay) */
        nospill = (unsigned char *)realloc(nospill, (size_t)o->nv + 1);
        for (i = nns; i < o->nv; i++)
            nospill[i] = (unsigned char)(i >= nv0);
        nns = o->nv;
    }
    free(b0);
    free(unif);
    free(nospill);
    free(slot);
    free(vict);
    return 0;
}

/* (with the registers that keep what was loaded from the frame; where the machine has too few for those too,
   without them) */
/* PX_RACHECK: after the registers are given, follow which virtual register each machine register holds
   along every way through the function and report a read that finds another one there (a diagnosis: a read
   of what no way has written is reported too). */
static void ra_check(const struct px_mfunc *o)
{
    enum { NS = 264 };
    int ni = o->ni, nb = 0, i, k, b, ch, nbad = 0, pass;
    int *blk = (int *)malloc((size_t)(ni + 1) * sizeof(int)), *first, *last, *lab2blk, *st, cur[NS];
    for (i = 0; i < ni; i++) {
        if (i && (o->i[i].label >= 0 || ends_block(&o->i[i - 1])))
            nb++;
        blk[i] = nb;
    }
    nb++;
    first = (int *)malloc((size_t)(2 * nb + 2) * sizeof(int));
    last = first + nb + 1;
    lab2blk = (int *)malloc((size_t)(o->nlab + 1) * sizeof(int));
    st = (int *)malloc((size_t)nb * NS * sizeof(int));
    for (i = 0; i < o->nlab; i++)
        lab2blk[i] = -1;
    for (i = 0; i < ni; i++) {
        if (!i || blk[i] != blk[i - 1])
            first[blk[i]] = i;
        last[blk[i]] = i;
        if (o->i[i].label >= 0 && o->i[i].label < o->nlab)
            lab2blk[o->i[i].label] = blk[i];
    }
    for (i = 0; i < nb * NS; i++)
        st[i] = -2;
    for (k = 0; k < NS; k++)
        st[k] = -1;
    for (pass = 0; pass < 2; pass++) {
        do {
            ch = 0;
            for (b = 0; b < nb; b++) {
                int s2[2], x;
                const struct px_minsn *lm = &o->i[last[b]];
                if (st[b * NS] == -2 && b)
                    continue;
                memcpy(cur, st + b * NS, sizeof cur);
                for (i = first[b]; i <= last[b]; i++) {
                    const struct px_minsn *mi = &o->i[i];
                    for (k = 0; k < mi->nop; k++)
                        if (!mi->op[k].def || mi->op[k].def == 3) {
                            int v = mi->op[k].v, kd = o->vkind[v], p = o->phys[v], w = kd == PX_R_PRED ? 1 : mi->op[k].def == 3 ? 0 : width(kd), q;
                            if (p < 0)
                                continue;
                            if (kd == PX_R_PRED)
                                p += 256;
                            else if (mi->op[k].half)
                                p++, w = 1;
                            for (q = 0; q < w && p + q < NS; q++)
                                if (cur[p + q] != v && pass && nbad++ < 4000) {
                                    char bf[PX_MTEXT + 80];
                                    px_mprint(o, mi, bf);
                                    fprintf(stderr, "racheck: %d (statement %d): %s reads V%d in %s%d, which holds %d: %s\n", i, mi->stmt, mi->text[0] ? "it" : "?", v, kd == PX_R_PRED ? "P" : "R", kd == PX_R_PRED ? p - 256 : p + q, cur[p + q], bf);
                                }
                        }
                    if (mi->guard >= 0 && o->phys[mi->guard] >= 0 && cur[256 + o->phys[mi->guard]] != mi->guard && pass && nbad++ < 4000)
                        fprintf(stderr, "racheck: %d: the guard V%d in P%d, which holds %d\n", i, mi->guard, o->phys[mi->guard], cur[256 + o->phys[mi->guard]]);
                    for (k = 0; k < mi->nop; k++)
                        if (mi->op[k].def) {
                            int v = mi->op[k].v, kd = o->vkind[v], p = o->phys[v], w = kd == PX_R_PRED ? 1 : width(kd), q;
                            if (p < 0)
                                continue;
                            if (kd == PX_R_PRED)
                                p += 256;
                            for (q = 0; q < w && p + q < NS; q++)
                                cur[p + q] = v;
                        }
                }
                s2[0] = !((lm->target >= 0 && lm->guard < 0 && !lm->fall) || !strcmp(lm->text, "EXIT")) && b + 1 < nb ? b + 1 : -1;
                s2[1] = lm->target >= 0 && lm->target < o->nlab ? lab2blk[lm->target] : -1;
                for (x = 0; x < 2; x++)
                    if (s2[x] >= 0) {
                        int *t = st + s2[x] * NS;
                        if (t[0] == -2 && s2[x]) {
                            memcpy(t, cur, sizeof cur);
                            ch = 1;
                        } else
                            for (k = 0; k < NS; k++)
                                if (t[k] != cur[k] && t[k] != -1) {
                                    t[k] = -1;
                                    ch = 1;
                                }
                    }
            }
        } while (ch && !pass);
    }
    fprintf(stderr, "racheck: %d reads of a register that holds something else\n", nbad);
    free(blk);
    free(first);
    free(lab2blk);
    free(st);
}

int px_ra(struct px_mfunc *o, const char **err)
{
    int ncache = getenv("PX_LDCACHE") ? atoi(getenv("PX_LDCACHE")) : getenv("PX_RA0") ? 0 : 8, ni0 = o->ni, nv0 = o->nv;
    long frame0 = o->frame;
    struct px_minsn *i0;
    unsigned char *k0;
    if (ncache > 16)
        ncache = 16;
    if (ncache <= 0)
        return ra_run(o, err, 0);
    i0 = (struct px_minsn *)malloc(((size_t)ni0 + 1) * sizeof *i0);
    k0 = (unsigned char *)malloc((size_t)nv0 + 1);
    memcpy(i0, o->i, (size_t)ni0 * sizeof *i0);
    memcpy(k0, o->vkind, (size_t)nv0);
    if (ra_run(o, err, ncache)) {
        free(i0);
        free(k0);
        return 1;
    }
    free(o->i);
    free(o->phys);
    o->phys = 0;
    o->i = i0;
    o->ni = ni0;
    o->vkind = (unsigned char *)realloc(o->vkind, (size_t)nv0 + 1);
    memcpy(o->vkind, k0, (size_t)nv0);
    o->nv = nv0;
    o->frame = frame0;
    free(k0);
    return ra_run(o, err, 0);
}

/* An instruction as text with the machine's registers; a branch's target as ".L<n>". */
int px_mprint_phys(const struct px_mfunc *o, const struct px_minsn *mi, char *b)
{
    int n = 0;
    const char *p;
    if (mi->guard >= 0)
        n += sprintf(b + n, "@%sP%d ", mi->gneg ? "!" : "", o->phys[mi->guard]);
    for (p = mi->text; *p; p++) {
        if (*p == '\1') {
            const struct px_mop *q = &mi->op[p[1] - '0'];
            p++;
            if (o->vkind[q->v] == PX_R_PRED)
                n += sprintf(b + n, "P%d", o->phys[q->v]);
            else
                n += sprintf(b + n, "R%d", o->phys[q->v] + q->half);
        } else
            b[n++] = *p;
    }
    if (mi->target >= 0)
        n += sprintf(b + n, " .L%d", mi->target);
    b[n] = 0;
    return n;
}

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

#define NVICT 24

/* How many registers the function may name. A kernel says how many threads a block has at most (.maxntid) and
   how many blocks must fit a multiprocessor at once (.minnctapersm): the multiprocessor's 65536 registers are
   shared out among those threads, whole warps of them, and the count the cubin states is two more than are
   named. .maxnreg is a limit by itself. */
static int reg_limit(const struct px_func *f)
{
    long lim = NREG, thr = 1, k;
    if (f->maxnreg && (long)f->maxnreg - 2 < lim)
        lim = (long)f->maxnreg - 2;
    if (f->maxntid[0]) {
        for (k = 0; k < 3; k++)
            if (f->maxntid[k])
                thr *= (long)f->maxntid[k];
        thr = (thr + 31) / 32 * 32 * (f->minnctapersm ? (long)f->minnctapersm : 1);
        if (65536 / thr - 2 < lim)
            lim = 65536 / thr - 2;
    }
    /* (PX_MAXREG: a lower limit, to try what is put in the frame) */
    if (getenv("PX_MAXREG") && atol(getenv("PX_MAXREG")) < lim)
        lim = atol(getenv("PX_MAXREG"));
    return lim < 16 ? 16 : (int)lim;
}

/* one try; 0 with *nvict registers to put in memory (none: it cannot be helped) */
static int ra_try(struct px_mfunc *o, const char **err, const unsigned char *nospill, int nns, int *vict, int *nvict)
{
    static char errbuf[200];
    int ni = o->ni, nv = o->nv, nb = 0, i, k, b, w = (nv + 31) / 32, ch, nstmt = o->nlab;
    int *blk = (int *)malloc((size_t)(ni + 1) * sizeof(int)), *first, *last, *lab2blk, *lo, *hi, *act, nact = 0, niv = 0;
    unsigned *in, *out, *gen, *kill;
    struct iv *ivs;
    unsigned char usedr[NREG + 1], usedp[NPRED];
    int nreg = reg_limit(o->f);
    *nvict = 0;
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
            int v = mi->op[k].v, partial = mi->op[k].def && (mi->guard >= 0 || mi->op[k].def == 1) && (mi->guard >= 0 || (wide(o->vkind[v]) && (mi->op[k].half || !strncmp(mi->text, "MOV \1", 5))));
            if ((!mi->op[k].def || partial) && !BIT(kill, b, v))
                SET(gen, b, v);
        }
        for (k = 0; k < mi->nop; k++)
            if (mi->op[k].def && mi->guard < 0)
                SET(kill, b, mi->op[k].v);
    }
    do {
        ch = 0;
        for (b = nb; b-- > 0;) {
            const struct px_minsn *mi = &o->i[last[b]];
            int uncond = (mi->target >= 0 || !strcmp(mi->text, "EXIT")) && mi->guard < 0 && !mi->fall, t = mi->target >= 0 ? lab2blk[mi->target] : -1;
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
        for (k = 0; k < nv; k++) {
            if (BIT(in, b, k))
                EXT(k, first[b]);
            if (BIT(out, b, k))
                EXT(k, last[b]);
        }
    for (i = 0; i < ni; i++) {
        if (o->i[i].guard >= 0)
            EXT(o->i[i].guard, i);
        for (k = 0; k < o->i[i].nop; k++)
            EXT(o->i[i].op[k].v, i);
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
            if (ivs[act[j]].b < ivs[i].a) {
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
        if (kind == PX_R_PRED) {
            for (j = 0; j < NPRED && r < 0; j++)
                if (!usedp[j])
                    r = j;
            if (r >= 0)
                usedp[r] = 1;
        } else if (wide(kind)) {
            int wd = width(kind), q;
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
            sprintf(errbuf, "%s: more %s alive at once than the machine has (at instruction %d of %d)", o->f->name,
                    kind == PX_R_PRED ? "predicates" : "registers", ivs[i].a, ni);
            *err = errbuf;
            if (kind != PX_R_PRED) {
                /* the ones alive here that may go to memory, those that end last first */
                int n = 0, q, x;
                for (j = 0; j < nact; j++) {
                    int u = ivs[act[j]].v;
                    if (o->vkind[u] == PX_R_PRED || o->vkind[u] == PX_R_B128 || (u < nns && nospill[u]))
                        continue;
                    /* (vict holds interval numbers, by their ends, the furthest first) */
                    for (q = n; q > 0 && ivs[vict[q - 1]].b < ivs[act[j]].b; q--)
                        if (q < NVICT)
                            vict[q] = vict[q - 1];
                    if (q < NVICT)
                        vict[q] = act[j];
                    if (n < NVICT)
                        n++;
                }
                for (x = 0; x < n; x++)
                    vict[x] = ivs[vict[x]].v;
                *nvict = n;
            }
            free(blk);
            free(first);
            free(lab2blk);
            free(in);
            free(lo);
            free(ivs);
            free(act);
            return 0;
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
    return 1;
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

int px_ra(struct px_mfunc *o, const char **err)
{
    unsigned char *nospill = 0;
    int nns = 0, vict[NVICT], nvict, round, capv = 0;
    long *slot = 0; /* of a register in memory: its place from R1, else -1 */
    long top = o->frame;
    o->phys = 0;
    for (round = 0; round < 4000; round++) {
        struct px_minsn *ni;
        int i, k, n = 0, x, nv0 = o->nv;
        if (ra_try(o, err, nospill, nns, vict, &nvict)) {
            o->frame = (top + 15) / 16 * 16;
            free(nospill);
            free(slot);
            return 1;
        }
        if (!nvict)
            break;
        slot = (long *)realloc(slot, (size_t)(nv0 + 1) * sizeof *slot);
        for (i = 0; i < nv0; i++)
            slot[i] = -1;
        for (x = 0; x < nvict; x++) {
            long sz = width(o->vkind[vict[x]]) * 4;
            top = (top + sz - 1) / sz * sz;
            slot[vict[x]] = top;
            top += sz;
        }
        /* every instruction that names one: a register of its own, loaded before and stored after */
        ni = (struct px_minsn *)malloc(((size_t)o->ni * 3 + 16) * sizeof *ni);
        for (i = 0; i < o->ni; i++) {
            struct px_minsn cur = o->i[i];
            int nafter = 0, done[PX_MAXOPS], nd = 0;
            struct px_minsn post[PX_MAXOPS];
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
                            if (cur.guard >= 0 || (cur.op[q].def == 1 && wd64 && (cur.op[q].half || !strncmp(cur.text, "MOV \1", 5))))
                                rd = 1;
                        } else
                            rd = 1;
                    }
                t = newvreg(o, o->vkind[v], &capv);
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
        }
        free(o->i);
        o->i = ni;
        o->ni = n;
        /* (the new registers live for one instruction: they stay) */
        nospill = (unsigned char *)realloc(nospill, (size_t)o->nv + 1);
        for (i = nns; i < o->nv; i++)
            nospill[i] = (unsigned char)(i >= nv0);
        nns = o->nv;
    }
    free(nospill);
    free(slot);
    return 0;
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

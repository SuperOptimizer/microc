/* flow.c - control flow and data flow over a lifted function.
 *
 * Successors: the next instruction, unless the instruction is an
 * unguarded EXIT / RET / BRA; the target of a BRA; for BSYNC Bn, the
 * target of each BSSY Bn that encloses it (ptxas puts the BSYNC inside the
 * region its BSSY opens).  BSSY itself only falls through: control reaches
 * its target through the BSYNC.
 *
 * live_out: backward, may; a guarded definition does not end a range; RET
 *           and CALL want everything (their conventions are not modelled).
 * def_in:   forward, must; what a kernel may read without having written
 *           it is nothing, which is the check `sasstool live` makes of
 *           roles.c. */
#include "roles.h"
#include <stdlib.h>
#include <string.h>

void sf_put(struct sf_set *s, const struct sass_reg *r)
{
    unsigned i;
    for (i = r->n; i < (unsigned)r->n + r->w; i++) {
        if (r->kind == SASS_RK_R) s->r[(i >> 6) & 3] |= (sass_u64)1 << (i & 63);
        else if (r->kind == SASS_RK_UR) s->ur[(i >> 6) & 3] |= (sass_u64)1 << (i & 63);
        else if (r->kind == SASS_RK_P) s->p |= 1u << (i & 7);
        else s->p |= 256u << (i & 7);
    }
}

static void sf_del(struct sf_set *s, const struct sass_reg *r)
{
    unsigned i;
    for (i = r->n; i < (unsigned)r->n + r->w; i++) {
        if (r->kind == SASS_RK_R) s->r[(i >> 6) & 3] &= ~((sass_u64)1 << (i & 63));
        else if (r->kind == SASS_RK_UR) s->ur[(i >> 6) & 3] &= ~((sass_u64)1 << (i & 63));
        else if (r->kind == SASS_RK_P) s->p &= ~(1u << (i & 7));
        else s->p &= ~(256u << (i & 7));
    }
}

static int has1(const struct sf_set *s, int kind, unsigned i)
{
    if (kind == SASS_RK_R) return (int)((s->r[(i >> 6) & 3] >> (i & 63)) & 1);
    if (kind == SASS_RK_UR) return (int)((s->ur[(i >> 6) & 3] >> (i & 63)) & 1);
    if (kind == SASS_RK_P) return (int)((s->p >> (i & 7)) & 1);
    return (int)((s->p >> (8 + (i & 7))) & 1);
}

int sf_has(const struct sf_set *s, const struct sass_reg *r)
{
    unsigned i;
    for (i = r->n; i < (unsigned)r->n + r->w; i++)
        if (has1(s, r->kind, i)) return 1;
    return 0;
}

int sf_hasall(const struct sf_set *s, const struct sass_reg *r)
{
    unsigned i;
    for (i = r->n; i < (unsigned)r->n + r->w; i++)
        if (!has1(s, r->kind, i)) return 0;
    return 1;
}

static void set_all(struct sf_set *s) { memset(s, 0xff, sizeof *s); }

static int set_or(struct sf_set *a, const struct sf_set *b)
{
    struct sf_set o = *a;
    int i;
    for (i = 0; i < 4; i++) a->r[i] |= b->r[i], a->ur[i] |= b->ur[i];
    a->p |= b->p;
    return memcmp(&o, a, sizeof o) != 0;
}

static int set_and(struct sf_set *a, const struct sf_set *b)
{
    struct sf_set o = *a;
    int i;
    for (i = 0; i < 4; i++) a->r[i] &= b->r[i], a->ur[i] &= b->ur[i];
    a->p &= b->p;
    return memcmp(&o, a, sizeof o) != 0;
}

static int cls_is(const struct sass_insn *in, const char *pre)
{
    return in->cls >= 0 && strncmp(sass_classes[in->cls].name, pre, strlen(pre)) == 0;
}

static unsigned breg(const struct sass_insn *in)
{
    const struct sass_class *c = &sass_classes[in->cls];
    int i;
    for (i = 0; i < c->nf; i++)
        if (c->f[i].kind == SASS_K_BREG) return (unsigned)in->f[i];
    return 0;
}

int sf_build(struct sf_flow *w, const struct sp_func *f)
{
    int n = f->n, i, k, changed, *pos;
    memset(w, 0, sizeof *w);
    w->f = f;
    w->ru = (struct sass_ru *)calloc((size_t)n + 1, sizeof *w->ru);
    w->succ = (int *)malloc(((size_t)n + 1) * 2 * sizeof(int));
    w->live_out = (struct sf_set *)calloc((size_t)n + 1, sizeof *w->live_out);
    w->def_in = (struct sf_set *)calloc((size_t)n + 1, sizeof *w->def_in);
    pos = (int *)malloc(((size_t)f->nextid + 1) * sizeof(int));
    for (i = 0; i < f->nextid; i++) pos[i] = -1;
    for (i = 0; i < n; i++) pos[f->v[i].id] = i;
    for (i = 0; i < n; i++) {
        const struct sp_ins *p = &f->v[i];
        struct sass_ru *ru = &w->ru[i];
        int cond, fall = 1, tgt = -1;
        sass_roles(&p->in, ru);
        if (ru->flags & SASS_RU_UNSURE) w->unsure++;
        cond = (ru->flags & SASS_RU_COND) != 0;
        if (p->in.cls >= 0) {
            if (cls_is(&p->in, "BRA_")) {
                /* a BRA with a predicate operand branches on it */
                int j, pu = 0;
                for (j = 0; j < ru->nu; j++) pu |= ru->use[j].kind == SASS_RK_P || ru->use[j].kind == SASS_RK_UP;
                tgt = p->tgt >= 0 ? pos[p->tgt] : -1;
                fall = cond || pu;
            } else if (ru->flags & (SASS_RU_EXIT | SASS_RU_RET)) {
                fall = cond;
            }
            /* everything else with a pc-relative operand falls through: BSSY (its target is
             * reached from the BSYNC), CALL, and WARPSYNC.COLLECTIVE, whose operand is the end
             * of a region that is always run (what the region writes is read after it) */
        }
        w->succ[2 * i] = fall && i + 1 < n ? i + 1 : -1;
        w->succ[2 * i + 1] = tgt;
    }
    /* BSYNC Bn -> the target of each BSSY Bn that encloses it */
    w->bsync_to = (int *)malloc(((size_t)n + 1) * 2 * sizeof(int));
    for (i = 0; i < n; i++) {
        if (!cls_is(&f->v[i].in, "BSYNC_")) continue;
        for (k = i - 1; k >= 0; k--) {
            int t;
            if (!cls_is(&f->v[k].in, "BSSY_") || breg(&f->v[k].in) != breg(&f->v[i].in) || f->v[k].tgt < 0) continue;
            t = pos[f->v[k].tgt];
            if (t > i) {
                if (t != i + 1 || w->succ[2 * i] < 0) {
                    w->bsync_to[2 * w->nbs] = i;
                    w->bsync_to[2 * w->nbs + 1] = t;
                    w->nbs++;
                }
                break; /* the innermost */
            }
        }
    }

    /* live_out, backward */
    do {
        changed = 0;
        for (i = n - 1; i >= 0; i--) {
            struct sf_set out, in_;
            int j, s;
            memset(&out, 0, sizeof out);
            for (j = 0; j < 2; j++) {
                s = w->succ[2 * i + j];
                if (s >= 0) {
                    /* live-in of s = (live_out[s] - def[s]) + use[s] */
                    const struct sass_ru *ru = &w->ru[s];
                    in_ = w->live_out[s];
                    if (ru->flags & (SASS_RU_CALL | SASS_RU_RET | SASS_RU_UNSURE)) set_all(&in_);
                    else {
                        if (!(ru->flags & (SASS_RU_COND | SASS_RU_MAYDEF)))
                            for (k = 0; k < ru->nd; k++) sf_del(&in_, &ru->def[k]);
                        for (k = 0; k < ru->nu; k++) sf_put(&in_, &ru->use[k]);
                    }
                    set_or(&out, &in_);
                }
            }
            for (j = 0; j < w->nbs; j++)
                if (w->bsync_to[2 * j] == i) {
                    const struct sass_ru *ru;
                    s = w->bsync_to[2 * j + 1];
                    ru = &w->ru[s];
                    in_ = w->live_out[s];
                    if (ru->flags & (SASS_RU_CALL | SASS_RU_RET | SASS_RU_UNSURE)) set_all(&in_);
                    else {
                        if (!(ru->flags & (SASS_RU_COND | SASS_RU_MAYDEF)))
                            for (k = 0; k < ru->nd; k++) sf_del(&in_, &ru->def[k]);
                        for (k = 0; k < ru->nu; k++) sf_put(&in_, &ru->use[k]);
                    }
                    set_or(&out, &in_);
                }
            if (memcmp(&out, &w->live_out[i], sizeof out)) {
                w->live_out[i] = out;
                changed = 1;
            }
        }
    } while (changed);

    /* def_in, forward: everything, then intersect along the edges */
    for (i = 0; i < n; i++) set_all(&w->def_in[i]);
    if (n) memset(&w->def_in[0], 0, sizeof w->def_in[0]);
    do {
        changed = 0;
        for (i = 0; i < n; i++) {
            struct sf_set out = w->def_in[i];
            const struct sass_ru *ru = &w->ru[i];
            int j;
            if (ru->flags & (SASS_RU_CALL | SASS_RU_UNSURE)) set_all(&out);
            else if (!(ru->flags & SASS_RU_MAYDEF) || ru->nd <= SASS_MAXDEF)
                for (k = 0; k < ru->nd; k++) sf_put(&out, &ru->def[k]);
            for (j = 0; j < 2; j++)
                if (w->succ[2 * i + j] > 0) changed |= set_and(&w->def_in[w->succ[2 * i + j]], &out);
            for (j = 0; j < w->nbs; j++)
                if (w->bsync_to[2 * j] == i) changed |= set_and(&w->def_in[w->bsync_to[2 * j + 1]], &out);
        }
    } while (changed);
    free(pos);
    return 0;
}

void sf_free(struct sf_flow *w)
{
    free(w->ru);
    free(w->succ);
    free(w->bsync_to);
    free(w->live_out);
    free(w->def_in);
}

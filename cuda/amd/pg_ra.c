/* pg_ra.c - machine registers for the lowering's virtual ones, the code with its kernel descriptor, and the program:
   pg_compile (the modules, their globals, each kernel) and its blob (pg_save / pg_load).

   Liveness is over the PTX function's own blocks (a thread's view: pg.h), per virtual register, by dataflow. A
   register's interval is from the first to the last place it is live, in the code's order; two registers whose
   intervals do not overlap may share machine registers (linear scan). What a loop of the lowering's own (MF_LOOP0 to
   MF_LOOP1) touches is live through all of it.

   When they do not fit, the kernel is lowered again with c->spill (the thread's local memory addressed from the
   start, sbase) and the scan sends to memory, each time it runs out, the live register whose interval ends last;
   such a register is loaded into a reload register (the top PG_RELOAD) before each instruction that reads it and
   stored after each that writes it. */
#include "pgi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VID(r) (((r)-GR_VV(0)) / 4)
#define VPART(r) (((r)-GR_VV(0)) % 4)

/* a def of all of v (not a use) */
static int fulldef(struct pg_ctx *c, int i, int k)
{
    const struct gmi *m = &c->mi[i];
    int r = m->d[k], v = VID(r);
    if (c->mflag[i] & MF_KILL)
        return 1;
    if ((c->mflag[i] & MF_GUARD) && v < c->nptxv)
        return 0;
    if (m->op == G_V_WRITELANE_B32)
        return 0;
    if (v >= c->nptxv) /* (the lowering's temporaries are written whole before they are read) */
        return 1;
    return VPART(r) == 0 && m->dw[k] >= c->vr[v].nd;
}

typedef unsigned long long bw;
#define BW 64

int pg_hidden_of(unsigned kargs);

/* a load (ld) or store of nd dwords at reg from slot (a dword's index) of the registers' memory, whose address is in
   the pair at sb (2048 bytes past its start) */
static int spill_op(struct pg_ctx *c, struct gmi *m, int ld, int reg, int nd, int sb, int slot)
{
    char buf[128], rg[24];
    const char *err = 0;
    static const char *const sz[] = {"", "dword", "dwordx2", "dwordx3", "dwordx4"};
    if (nd == 1)
        snprintf(rg, sizeof rg, "v%d", reg);
    else
        snprintf(rg, sizeof rg, "v[%d:%d]", reg, reg + nd - 1);
    if (ld)
        snprintf(buf, sizeof buf, "global_load_%s %s, v[%d:%d], off offset:%d", sz[nd], rg, sb, sb + 1, 4 * slot - 2048);
    else
        snprintf(buf, sizeof buf, "global_store_%s v[%d:%d], %s, off offset:%d", sz[nd], sb, sb + 1, rg, 4 * slot - 2048);
    if (gcn_parse(c->t, buf, m, 0, 0, &err))
        pg_fail(c, "internal: \"%s\": %s", buf, err ? err : "?");
    return 1;
}
/* the loads done (ld), or the stores */
static int spill_wait(struct pg_ctx *c, struct gmi *m, int ld)
{
    const char *err = 0;
    if (gcn_parse(c->t, ld == 2 ? "s_waitcnt vmcnt(0) lgkmcnt(0)" : ld ? "s_waitcnt vmcnt(0)" : "s_waitcnt_vscnt null, 0", m, 0, 0, &err))
        pg_fail(c, "internal: s_waitcnt: %s", err ? err : "?");
    return 1;
}

int pg_finish(struct pg_ctx *c, struct pg_kernel *k)
{
    int nv = c->nvr, nb = c->nblk, i, j, b, w = (nv + BW - 1) / BW, changed;
    bw *use = (bw *)calloc((size_t)nb * w + 1, sizeof(bw)), *def = (bw *)calloc((size_t)nb * w + 1, sizeof(bw));
    bw *in = (bw *)calloc((size_t)nb * w + 1, sizeof(bw)), *out = (bw *)calloc((size_t)nb * w + 1, sizeof(bw));
    int *first = (int *)malloc((size_t)(nb + 1) * sizeof(int)), *last = (int *)malloc((size_t)(nb + 1) * sizeof(int));
    int *lo = (int *)malloc((size_t)(nv + 1) * sizeof(int)), *hi = (int *)malloc((size_t)(nv + 1) * sizeof(int));
    int *phys = (int *)malloc((size_t)(nv + 1) * sizeof(int)), *order = (int *)malloc((size_t)(nv + 1) * sizeof(int));
    int *slot = (int *)malloc((size_t)(nv + 1) * sizeof(int)), nslot = 0;
    /* (a block of up to .maxntid / .reqntid threads, else 256: a launch of more that does not fit fails, amd.c) */
    int lim = gcn_vbudget(c->t, c->maxntid ? c->maxntid : 256);
    int maxv = 0, nord = 0, base, top = c->spill ? lim - PG_RELOAD : lim;
    for (b = 0; b < nb; b++)
        first[b] = -1, last[b] = -1;
    for (i = 0; i < c->nmi; i++) {
        b = c->mblk[i];
        if (b < 0)
            continue;
        if (first[b] < 0)
            first[b] = i;
        last[b] = i;
    }
    /* use and def of each block (backwards) */
    for (b = 0; b < nb; b++) {
        bw *U = use + (size_t)b * w, *D = def + (size_t)b * w;
        if (first[b] < 0)
            continue;
        for (i = last[b]; i >= first[b]; i--) {
            const struct gmi *m = &c->mi[i];
            if (c->mblk[i] != b)
                continue;
            for (j = 0; j < m->nd; j++)
                if (GR_ISVV(m->d[j])) {
                    int v = VID(m->d[j]);
                    if (fulldef(c, i, j)) {
                        D[v / BW] |= 1ull << (v % BW);
                        U[v / BW] &= ~(1ull << (v % BW));
                    } else
                        U[v / BW] |= 1ull << (v % BW);
                }
            if (c->mflag[i] & MF_KILL)
                continue;
            for (j = 0; j < 4; j++)
                if (GR_ISVV(m->s[j])) {
                    int v = VID(m->s[j]);
                    U[v / BW] |= 1ull << (v % BW);
                }
        }
    }
    /* live in = use | (out & ~def), out = the successors' in */
    do {
        changed = 0;
        for (b = nb - 1; b >= 0; b--) {
            bw *O = out + (size_t)b * w, *I = in + (size_t)b * w, *U = use + (size_t)b * w, *D = def + (size_t)b * w;
            for (j = 0; j < 2; j++) {
                int s = c->bsucc[2 * b + j], x;
                if (s < 0)
                    continue;
                for (x = 0; x < w; x++)
                    O[x] |= in[(size_t)s * w + x];
            }
            for (j = 0; j < w; j++) {
                bw n = U[j] | (O[j] & ~D[j]);
                if (n != I[j]) {
                    I[j] = n;
                    changed = 1;
                }
            }
        }
    } while (changed);
    /* intervals */
    for (i = 0; i < nv; i++)
        lo[i] = 1 << 30, hi[i] = -1;
    for (i = 0; i < c->nmi; i++) {
        const struct gmi *m = &c->mi[i];
        for (j = 0; j < m->nd; j++)
            if (GR_ISVV(m->d[j])) {
                int v = VID(m->d[j]);
                if (i < lo[v]) lo[v] = i;
                if (i > hi[v]) hi[v] = i;
            }
        for (j = 0; j < 4; j++)
            if (GR_ISVV(m->s[j])) {
                int v = VID(m->s[j]);
                if (i < lo[v]) lo[v] = i;
                if (i > hi[v]) hi[v] = i;
            }
    }
    for (b = 0; b < nb; b++) {
        if (first[b] < 0)
            continue;
        for (i = 0; i < nv; i++) {
            if (in[(size_t)b * w + i / BW] >> (i % BW) & 1)
                if (first[b] < lo[i]) lo[i] = first[b];
            if (out[(size_t)b * w + i / BW] >> (i % BW) & 1)
                if (last[b] > hi[i]) hi[i] = last[b];
        }
    }
    /* the lowering's loops */
    for (i = 0; i < c->nmi; i++)
        if (c->mflag[i] & MF_LOOP0) {
            int e = i, x;
            while (e < c->nmi && !(c->mflag[e] & MF_LOOP1))
                e++;
            for (x = 0; x < nv; x++)
                if (hi[x] >= i && lo[x] <= e) {
                    if (i < lo[x]) lo[x] = i;
                    if (e > hi[x]) hi[x] = e;
                }
        }
    if (c->sbase >= 0) /* (the spill code comes later: everywhere) */
        lo[c->sbase] = lo[c->sbase] < 1 << 30 ? lo[c->sbase] : 0, hi[c->sbase] = c->nmi;
    /* linear scan */
    for (i = 0; i < nv; i++)
        if (hi[i] >= 0)
            order[nord++] = i;
    {
        /* (sorted by start: counting by position) */
        int *cnt = (int *)calloc((size_t)c->nmi + 2, sizeof(int)), *tmp = (int *)malloc((size_t)(nord + 1) * sizeof(int));
        for (i = 0; i < nord; i++)
            cnt[lo[order[i]] + 1]++;
        for (i = 0; i <= c->nmi; i++)
            cnt[i + 1] += cnt[i];
        for (i = 0; i < nord; i++)
            tmp[cnt[lo[order[i]]]++] = order[i];
        memcpy(order, tmp, (size_t)nord * sizeof(int));
        free(cnt);
        free(tmp);
    }
    base = PG_VMASK + c->nmaskv;
    {
        int busy[512], align2 = c->t->fam == GFX942;
        int *act = (int *)malloc((size_t)(nord + 1) * sizeof(int)), na = 0, x;
        for (i = 0; i < 512; i++)
            busy[i] = i < base;
        for (x = 0; x < nord; x++) {
            int v = order[x], nd = c->vr[v].nd, r;
            /* expire */
            for (j = 0; j < na;) {
                int u = act[j];
                if (hi[u] < lo[v]) {
                    int q;
                    for (q = 0; q < c->vr[u].nd; q++)
                        busy[phys[u] + q] = 0;
                    act[j] = act[--na];
                } else
                    j++;
            }
            slot[v] = -1;
        again:
            for (r = base; r + nd <= top; r++) {
                int q, ok = 1;
                if (align2 && nd > 1 && (r & 1))
                    continue;
                for (q = 0; q < nd && ok; q++)
                    ok = !busy[r + q];
                if (ok)
                    break;
            }
            if (r + nd > top && c->spill) {
                /* to memory: of v and the live ones, the one whose interval ends last */
                int best = v, bj = -1, q;
                for (j = 0; j < na; j++)
                    if (act[j] != c->sbase && act[j] != c->lbase && hi[act[j]] > hi[best])
                        best = act[j], bj = j;
                if (best == v && (v == c->sbase || v == c->lbase)) {
                    snprintf(c->why, 256, "%s: internal: the registers' memory has no register", c->kf->name);
                    free(act);
                    goto fail;
                }
                slot[best] = nslot;
                nslot += c->vr[best].nd;
                if (best == v)
                    continue;
                for (q = 0; q < c->vr[best].nd; q++)
                    busy[phys[best] + q] = 0;
                act[bj] = act[--na];
                goto again;
            }
            if (r + nd > top) {
                if (getenv("PG_RADEBUG")) {
                    int q;
                    fprintf(stderr, "at %d (%d instructions, %d PTX vregs):", lo[v], c->nmi, c->nptxv);
                    for (q = 0; q < na; q++)
                        fprintf(stderr, " v%d[%d,%d]%s", act[q], lo[act[q]], hi[act[q]], act[q] < c->nptxv ? "p" : "");
                    fprintf(stderr, "\n");
                }
                free(act);
                free(use), free(def), free(in), free(out), free(first), free(last), free(lo), free(hi), free(phys), free(order), free(slot);
                return 2; /* (again, with spilling) */
            }
            phys[v] = r;
            for (j = 0; j < nd; j++)
                busy[r + j] = 1;
            if (r + nd > maxv)
                maxv = r + nd;
            act[na++] = v;
        }
        free(act);
    }
    if (maxv < base)
        maxv = base;
    if (nslot > 1024 || c->sfirst + 4u * (unsigned)nslot > 65536) {
        snprintf(c->why, 256, "%s: %d registers' worth do not fit in %d vector registers and 4 KB of memory", c->kf->name, nslot, lim);
        goto fail;
    }
    if (nslot) {
        if (top > maxv)
            maxv = top;
        if (top + PG_RELOAD > maxv)
            maxv = top + PG_RELOAD;
        c->frame = c->sfirst + 4u * (unsigned)nslot;
    }
    /* rewrite, and away with the pseudo instructions; a register in memory is loaded into one of the reload
       registers (from top) before an instruction that reads it (or writes only part of it) and stored after one that
       writes it */
    {
        int n = 0, cap = c->nmi + 16;
        struct gmi *nm = (struct gmi *)malloc((size_t)cap * sizeof *nm);
        for (i = 0; i < c->nmi; i++) {
            struct gmi m = c->mi[i];
            int sv[8], sr[8], ns = 0, used[8], defd[8], rr = top, x;
            if (m.op == G_LABEL && m.imm < 0)
                continue;
            /* the registers in memory it names */
            for (j = 0; j < m.nd + 4; j++) {
                int r = j < m.nd ? m.d[j] : m.s[j - m.nd], v;
                if (!GR_ISVV(r) || slot[VID(r)] < 0)
                    continue;
                v = VID(r);
                for (x = 0; x < ns && sv[x] != v; x++)
                    ;
                if (x == ns) {
                    sv[ns] = v, sr[ns] = rr, used[ns] = 0, defd[ns] = 0;
                    rr += c->vr[v].nd;
                    ns++;
                }
                if (j < m.nd) {
                    defd[x] = 1;
                    if (!fulldef(c, i, j))
                        used[x] = 1;
                } else
                    used[x] = 1;
            }
            if (rr > top + PG_RELOAD) {
                snprintf(c->why, 256, "%s: internal: an instruction with too many registers in memory", c->kf->name);
                free(nm);
                goto fail;
            }
            if (n + 2 * ns + 5 > cap) {
                cap = cap * 2 + 2 * ns + 4;
                nm = (struct gmi *)realloc(nm, (size_t)cap * sizeof *nm);
            }
            for (x = 0; x < ns; x++)
                if (used[x])
                    n += spill_op(c, &nm[n], 1, sr[x], c->vr[sv[x]].nd, phys[c->sbase], slot[sv[x]]);
            if (ns)
                n += spill_wait(c, &nm[n], 1);
            for (j = 0; j < m.nd; j++)
                if (GR_ISVV(m.d[j])) {
                    int v = VID(m.d[j]);
                    for (x = 0; x < ns && sv[x] != v; x++)
                        ;
                    m.d[j] = GR_V((x < ns ? sr[x] : phys[v]) + VPART(m.d[j]));
                }
            for (j = 0; j < 4; j++)
                if (GR_ISVV(m.s[j])) {
                    int v = VID(m.s[j]);
                    for (x = 0; x < ns && sv[x] != v; x++)
                        ;
                    m.s[j] = GR_V((x < ns ? sr[x] : phys[v]) + VPART(m.s[j]));
                }
            nm[n++] = m;
            for (x = 0; x < ns && !defd[x]; x++)
                ;
            if (x < ns) /* (the instruction may be a load: its result there first) */
                n += spill_wait(c, &nm[n], 2);
            for (x = 0; x < ns; x++)
                if (defd[x])
                    n += spill_op(c, &nm[n], 0, sr[x], c->vr[sv[x]].nd, phys[c->sbase], slot[sv[x]]);
            if (ns)
                n += spill_wait(c, &nm[n], 0);
        }
        free(c->mi);
        c->mi = nm;
        c->nmi = n;
        c->cmi = cap;
    }
    /* PG_LIST=1 every kernel's code, PG_LIST=NAME that kernel's */
    if (getenv("PG_LIST") && (!strcmp(getenv("PG_LIST"), "1") || (k->name && !strcmp(getenv("PG_LIST"), k->name)))) {
        fprintf(stderr, "%s:\n", k->name ? k->name : "?");
        char buf[256];
        for (i = 0; i < c->nmi; i++) {
            if (c->mi[i].op == G_LABEL)
                fprintf(stderr, "L%d:\n", c->mi[i].imm);
            else {
                gcn_print(c->t, &c->mi[i], buf, sizeof buf);
                fprintf(stderr, "    %s\n", buf);
            }
        }
    }
    {
        unsigned char *code;
        int size;
        unsigned rsrc1, rsrc2, *kd;
        if (gcn_assemble(c->t, c->mi, c->nmi, &code, &size)) {
            snprintf(c->why, 256, "%s: the code does not assemble", c->kf->name);
            goto fail;
        }
        k->code = (unsigned char *)calloc(1, (size_t)size + 256);
        memcpy(k->code + 256, code, (size_t)size);
        free(code);
        k->size = size + 256;
        kd = (unsigned *)k->code;
        kd[0] = c->lds;                     /* group_segment_fixed_size */
        kd[1] = 0;                          /* private */
        kd[2] = (unsigned)pg_hidden_of(c->kargs) + PG_H_SIZE; /* kernarg size */
        kd[4] = 256;                        /* kernel_code_entry_byte_offset (lo) */
        rsrc1 = (unsigned)((maxv + 7) / 8 - 1) | 3u << 16 | 3u << 18 | 1u << 21 | 1u << 23 | 1u << 30;
        rsrc2 = 2u << 1 | 1u << 7 | 1u << 8 | 1u << 9 | 2u << 11;
        kd[11] = 0;     /* rsrc3 */
        kd[12] = rsrc1;
        kd[13] = rsrc2;
        kd[14] = 1u << 3 | (c->t->wave == 32 ? 1u << 10 : 0); /* kernarg pointer; wave32 */
        k->nvgpr = maxv;
        k->nsgpr = PG_SNUM;
    }
    free(use), free(def), free(in), free(out), free(first), free(last), free(lo), free(hi), free(phys), free(order), free(slot);
    return 1;
fail:
    free(use), free(def), free(in), free(out), free(first), free(last), free(lo), free(hi), free(phys), free(order), free(slot);
    return 0;
}

/* the hidden arguments' offset (pg_lower's too) */
int pg_hidden_of(unsigned kargs)
{
    return (int)((kargs + 7) & ~7u);
}

/* ---- the program ---- */
static unsigned tsz(const char *t)
{
    int n;
    if (!t)
        return 4;
    t += *t == '.';
    n = atoi(t + strcspn(t, "0123456789"));
    return n >= 8 ? (unsigned)n / 8 : 1;
}

static int init_bytes(const char *text, unsigned char *d, long size, long esz)
{
    const char *p = strchr(text, '=');
    long at = 0;
    if (!p)
        return 1;
    p++;
    for (;;) {
        unsigned long long v;
        char *end;
        int k;
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '{' || *p == ',' || *p == '}')
            p++;
        if (!*p || *p == ';')
            return 1;
        if (p[0] == '0' && (p[1] == 'f' || p[1] == 'F' || p[1] == 'd' || p[1] == 'D'))
            v = strtoull(p + 2, &end, 16);
        else if (*p == '-')
            v = 0ull - strtoull(p + 1, &end, 0);
        else if (*p >= '0' && *p <= '9')
            v = strtoull(p, &end, 0);
        else
            return 0;
        if (at + esz > size)
            return 0;
        for (k = 0; k < esz; k++)
            d[at + k] = (unsigned char)(v >> (8 * k));
        at += esz;
        p = end;
    }
}

static void globals(struct pg_ctx *c, struct pg_program *p)
{
    int mi, i, j;
    for (mi = 0; mi < c->nmod; mi++)
        for (i = 0; i < c->mod[mi]->nvar; i++) {
            const struct px_var *v = &c->mod[mi]->var[i];
            int sp, ext;
            struct pg_global *g = 0;
            if (!v->space || strstr(v->space, ".shared") || strstr(v->space, ".local"))
                continue;
            sp = strstr(v->space, ".const") ? 2 : 1;
            ext = strstr(v->space, ".extern") != 0;
            for (j = 0; j < p->ng; j++)
                if (!strcmp(p->g[j].name, v->name))
                    g = &p->g[j];
            if (g && ext)
                continue;
            if (!g) {
                p->g = (struct pg_global *)realloc(p->g, (size_t)(p->ng + 1) * sizeof *p->g);
                g = &p->g[p->ng++];
                memset(g, 0, sizeof *g);
                g->name = strdup(v->name);
            }
            g->space = sp;
            g->ext = ext;
            g->align = v->align ? v->align : tsz(v->type);
            g->size = (unsigned long)tsz(v->type) * (v->count ? v->count : 1);
            free(g->init);
            g->init = 0;
            if (v->hasinit && !ext) {
                g->init = (unsigned char *)calloc(1, g->size + 1);
                if (!init_bytes(v->text, g->init, (long)g->size, (long)tsz(v->type)))
                    snprintf(c->why, 256, "%s: an initial value that is not a number (not done yet)", v->name);
            }
        }
}

int pg_compile(const struct gcn_target *t, const char *const *texts, int ntext, struct pg_program *out, char *why)
{
    struct px_module **mods = (struct px_module **)calloc((size_t)ntext + 1, sizeof *mods);
    int i, j, ok = 1;
    memset(out, 0, sizeof *out);
    out->gfxv = t->gfxv;
    why[0] = 0;
    for (i = 0; i < ntext; i++) {
        const char *err = 0;
        mods[i] = px_parse(texts[i], strlen(texts[i]), &err);
        if (!mods[i]) {
            snprintf(why, 256, "PTX not understood: %s", err ? err : "?");
            ok = 0;
            goto done;
        }
    }
    {
        struct pg_ctx g0;
        memset(&g0, 0, sizeof g0);
        g0.mod = mods;
        g0.nmod = ntext;
        g0.why = why;
        globals(&g0, out);
        if (why[0]) {
            ok = 0;
            goto done;
        }
    }
    for (i = 0; i < ntext && ok; i++)
        for (j = 0; j < mods[i]->nfn && ok; j++) {
            const struct px_func *f = &mods[i]->fn[j];
            struct pg_ctx *c;
            struct pg_kernel *k;
            int pi, spill = 0, r;
            if (!f->entry || !f->defined)
                continue;
        retry:
            c = (struct pg_ctx *)calloc(1, sizeof *c);
            c->spill = spill;
            c->t = t;
            c->why = why;
            c->mod = mods;
            c->nmod = ntext;
            c->prog = out;
            c->kf = f;
            c->km = mods[i];
            out->k = (struct pg_kernel *)realloc(out->k, (size_t)(out->nk + 1) * sizeof *out->k);
            k = &out->k[out->nk];
            memset(k, 0, sizeof *k);
            if (setjmp(c->fail)) {
                ok = 0;
            } else {
                pg_flatten(c);
                pg_lower(c);
                k->name = (char *)f->name; /* (for PG_LIST: the copy is made below) */
                r = pg_finish(c, k);
                k->name = 0;
                if (r == 2 && !spill) { /* the registers do not fit: again, with some of them in memory */
                    free(c->st), free(c->q), free(c->vr), free(c->pv), free(c->shoff), free(c->koff), free(c->ksize);
                    free(c->mi), free(c->mblk), free(c->mflag), free(c->bsucc), free(c->rank), free(c->labblk), free(c->bstart);
                    free(c);
                    spill = 1;
                    goto retry;
                }
                if (r != 1)
                    ok = 0;
            }
            if (ok) {
                k->name = strdup(f->name);
                k->lds = c->lds;
                k->frame = c->frame;
                k->kernarg = c->kargs;
                k->hidden = (unsigned)pg_hidden_of(c->kargs);
                k->nparam = c->nkp;
                k->poff = (unsigned *)malloc((size_t)(c->nkp + 1) * sizeof(unsigned));
                k->psize = (unsigned *)malloc((size_t)(c->nkp + 1) * sizeof(unsigned));
                for (pi = 0; pi < c->nkp; pi++)
                    k->poff[pi] = c->koff[pi], k->psize[pi] = c->ksize[pi];
                k->maxntid = c->maxntid;
                out->nk++;
            } else if (!why[0])
                snprintf(why, 256, "%s: not compiled", f->name);
            else {
                char b[256];
                snprintf(b, sizeof b, "%s", why);
                if (strncmp(b, f->name, strlen(f->name)))
                    snprintf(why, 256, "%s: %s", f->name, b);
            }
            free(c->st), free(c->q), free(c->vr), free(c->pv), free(c->shoff), free(c->koff), free(c->ksize);
            free(c->mi), free(c->mblk), free(c->mflag), free(c->bsucc), free(c->rank), free(c->labblk), free(c->bstart);
            free(c);
        }
done:
    for (i = 0; i < ntext; i++)
        if (mods[i])
            px_free(mods[i]);
    free(mods);
    if (!ok)
        pg_free(out);
    return ok;
}

void pg_free(struct pg_program *p)
{
    int i;
    for (i = 0; i < p->nk; i++) {
        free(p->k[i].name), free(p->k[i].code), free(p->k[i].poff), free(p->k[i].psize);
    }
    for (i = 0; i < p->ng; i++)
        free(p->g[i].name), free(p->g[i].init);
    free(p->k);
    free(p->g);
    memset(p, 0, sizeof *p);
}

/* ---- the blob: "AMDPG001", then counts, kernels and globals, every number a u32 or u64 little-endian ---- */
struct wb { unsigned char *b; size_t n, cap; };
static void wput(struct wb *w, const void *p, size_t n)
{
    if (w->n + n > w->cap) {
        w->cap = (w->n + n) * 2 + 256;
        w->b = (unsigned char *)realloc(w->b, w->cap);
    }
    memcpy(w->b + w->n, p, n);
    w->n += n;
}
static void w32(struct wb *w, unsigned x) { wput(w, &x, 4); }
static void wstr(struct wb *w, const char *s)
{
    unsigned n = (unsigned)strlen(s);
    w32(w, n);
    wput(w, s, n);
}

/* the blob: everything (code), or everything but the code (an HSA code object's MCUDA note: pg_elf.c) */
int pg_save_blob(const struct pg_program *p, unsigned char **out, size_t *size, int code)
{
    struct wb w = {0, 0, 0};
    int i, j;
    wput(&w, PG_MAGIC, 8);
    w32(&w, (unsigned)p->nk);
    w32(&w, (unsigned)p->ng);
    for (i = 0; i < p->nk; i++) {
        const struct pg_kernel *k = &p->k[i];
        wstr(&w, k->name);
        w32(&w, k->lds), w32(&w, k->frame), w32(&w, k->kernarg), w32(&w, k->hidden), w32(&w, (unsigned)k->nparam);
        w32(&w, (unsigned)k->nvgpr), w32(&w, (unsigned)k->nsgpr), w32(&w, k->maxntid);
        for (j = 0; j < k->nparam; j++)
            w32(&w, k->poff[j]), w32(&w, k->psize[j]);
        w32(&w, code ? (unsigned)k->size : 0);
        if (code)
            wput(&w, k->code, (size_t)k->size);
    }
    for (i = 0; i < p->ng; i++) {
        const struct pg_global *g = &p->g[i];
        unsigned long long sz = g->size;
        wstr(&w, g->name);
        w32(&w, (unsigned)g->space), w32(&w, g->align), w32(&w, (unsigned)g->ext), w32(&w, g->init != 0);
        wput(&w, &sz, 8);
        if (g->init)
            wput(&w, g->init, g->size);
    }
    w32(&w, p->gfxv);
    *out = w.b;
    *size = w.n;
    return 1;
}

struct rb { const unsigned char *b; size_t n, at; int bad; };
static void rget(struct rb *r, void *p, size_t n)
{
    if (r->at + n > r->n) {
        r->bad = 1;
        memset(p, 0, n);
        return;
    }
    memcpy(p, r->b + r->at, n);
    r->at += n;
}
static unsigned r32(struct rb *r) { unsigned x; rget(r, &x, 4); return x; }
static char *rstr(struct rb *r)
{
    unsigned n = r32(r);
    char *s;
    if (r->bad || n > r->n)
        return (r->bad = 1), strdup("");
    s = (char *)malloc(n + 1);
    rget(r, s, n);
    s[n] = 0;
    return s;
}

int pg_load_blob(const unsigned char *b, size_t size, struct pg_program *p)
{
    struct rb r = {b, size, 8, 0};
    int i, j;
    memset(p, 0, sizeof *p);
    if (size < 16 || memcmp(b, PG_MAGIC, 8))
        return 0;
    p->nk = (int)r32(&r);
    p->ng = (int)r32(&r);
    if (p->nk > 100000 || p->ng > 1000000)
        return 0;
    p->k = (struct pg_kernel *)calloc((size_t)p->nk + 1, sizeof *p->k);
    p->g = (struct pg_global *)calloc((size_t)p->ng + 1, sizeof *p->g);
    for (i = 0; i < p->nk && !r.bad; i++) {
        struct pg_kernel *k = &p->k[i];
        k->name = rstr(&r);
        k->lds = r32(&r), k->frame = r32(&r), k->kernarg = r32(&r), k->hidden = r32(&r), k->nparam = (int)r32(&r);
        k->nvgpr = (int)r32(&r), k->nsgpr = (int)r32(&r), k->maxntid = r32(&r);
        if (k->nparam > 4096) {
            r.bad = 1;
            break;
        }
        k->poff = (unsigned *)malloc((size_t)k->nparam * 4 + 4);
        k->psize = (unsigned *)malloc((size_t)k->nparam * 4 + 4);
        for (j = 0; j < k->nparam; j++)
            k->poff[j] = r32(&r), k->psize[j] = r32(&r);
        k->size = (int)r32(&r);
        if (r.bad || (size_t)k->size > size) {
            r.bad = 1;
            break;
        }
        k->code = (unsigned char *)malloc((size_t)k->size + 1);
        rget(&r, k->code, (size_t)k->size);
    }
    for (i = 0; i < p->ng && !r.bad; i++) {
        struct pg_global *g = &p->g[i];
        unsigned long long sz;
        int hasinit;
        g->name = rstr(&r);
        g->space = (int)r32(&r), g->align = r32(&r), g->ext = (int)r32(&r), hasinit = (int)r32(&r);
        rget(&r, &sz, 8);
        g->size = (unsigned long)sz;
        if (hasinit) {
            if (sz > size) {
                r.bad = 1;
                break;
            }
            g->init = (unsigned char *)malloc((size_t)sz + 1);
            rget(&r, g->init, (size_t)sz);
        }
    }
    if (!r.bad && r.at + 4 <= r.n)
        p->gfxv = r32(&r);
    if (r.bad) {
        pg_free(p);
        return 0;
    }
    return 1;
}

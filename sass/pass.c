/* pass.c - edits of ptxas output.
 *
 * A code section is lifted into a list of instructions in which every
 * pc-relative operand is a reference to another instruction of the list;
 * the list is edited; sp_emit writes the section back and repairs
 * everything in the file that holds a code offset:
 *
 *   pc-relative fields                      (BRA, BSSY, CALL.REL, ...)
 *   .nv.info.<fn>  EXIT_INSTR_OFFSETS, COOP_GROUP_INSTR_OFFSETS,
 *                  INT_WARP_WIDE_INSTR_OFFSETS, ANNOTATIONS,
 *                  UNUSED_LOAD_BYTE_OFFSET, INDIRECT_BRANCH_TARGETS
 *   .symtab        values and sizes of symbols in the section
 *   relocations    r_offset of those that patch the section, addends of
 *                  those that point into it; the address range after a
 *                  .debug_frame relocation
 *   the padding    8 NOPs and then up to a multiple of 128 bytes
 *
 * and cubin_layout then moves the sections behind it.  The Mercury copies
 * (.nv.capmerc.*, .nv.merc.*) are left as they were: the driver does not
 * read them (docs/sass-sm120.md).
 *
 * What stops a section from being edited is said, never guessed around: an
 * instruction with no class that might be pc-relative, a pc-relative operand
 * that leaves the section, an attribute this file does not know. */
#include "pass.h"
#include "cubin.h"
#include "roles.h"
#include "sass.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NOP_LO 0x0000000000007918ul
#define NOP_HI 0x000fc00000000000ul

static cu_u32 r32(const cu_u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (cu_u32)p[3] << 24; }
static void w32(cu_u8 *p, cu_u32 v)
{
    p[0] = (cu_u8)v;
    p[1] = (cu_u8)(v >> 8);
    p[2] = (cu_u8)(v >> 16);
    p[3] = (cu_u8)(v >> 24);
}
static cu_u64 r64(const cu_u8 *p) { return r32(p) | (cu_u64)r32(p + 4) << 32; }
static void w64(cu_u8 *p, cu_u64 v)
{
    w32(p, (cu_u32)v);
    w32(p + 4, (cu_u32)(v >> 32));
}

static int rel_field(const struct sass_insn *in)
{
    const struct sass_class *c;
    int i;
    if (in->cls < 0) return -1;
    c = &sass_classes[in->cls];
    for (i = 0; i < c->nf; i++)
        if (c->f[i].kind == SASS_K_REL) return i;
    return -1;
}

static int name_is(const struct sass_insn *in, const char *pre)
{
    return in->cls >= 0 && strncmp(sass_classes[in->cls].name, pre, strlen(pre)) == 0;
}

int sp_is_nop(const struct sass_insn *in) { return name_is(in, "NOP_"); }

/* ---- lifting ---- */

int sp_lift(struct cubin *cu, int sec, struct sp_func *f, char *why)
{
    const struct cu_sec *s = &cu->sec[sec];
    long n = (long)(s->size / 16), i;
    memset(f, 0, sizeof *f);
    f->cu = cu;
    f->sec = sec;
    f->oldsize = (long)s->size;
    if (s->size % 16) {
        sprintf(why, "%.100s: size not a multiple of 16", s->name);
        return 1;
    }
    f->v = (struct sp_ins *)calloc((size_t)(n ? n : 1), sizeof *f->v);
    f->n = f->cap = (int)n;
    f->oldn = (int)n;
    for (i = 0; i < n; i++) {
        struct sp_ins *p = &f->v[i];
        int r = sass_decode(r64(s->data + i * 16), r64(s->data + i * 16 + 8), &p->in);
        p->id = (int)i;
        p->old = i * 16;
        p->tgt = -1;
        p->relf = -1;
        if (r == SASS_E_STRAY) {
            sprintf(why, "%.100s+0x%lx: bits outside the class's fields", s->name, i * 16);
            return 1;
        }
        if (r == SASS_E_UNKNOWN) {
            /* an instruction without a class is carried as it is; that is
             * only right if it holds no code offset, which the opcodes
             * that do (branches, calls) are known not to allow */
            unsigned op = (unsigned)(p->in.raw_lo & 0xfff);
            if ((op & 0xff0) == 0x940 || op == 0x950 || op == 0x343 || op == 0x344 || op == 0x347 || op == 0x348) {
                sprintf(why, "%.100s+0x%lx: a control instruction with no class", s->name, i * 16);
                return 1;
            }
            f->nraw++;
            continue;
        }
        if (name_is(&p->in, "BRX") || name_is(&p->in, "JMX")) {
            sprintf(why, "%.100s+0x%lx: an indirect branch (its table is not rewritten yet)", s->name, i * 16);
            return 1;
        }
        p->relf = rel_field(&p->in);
        if (p->relf >= 0) {
            const struct sass_field *fd = &sass_classes[p->in.cls].f[p->relf];
            sass_u64 v = p->in.f[p->relf];
            long d, t;
            if (fd->width < 64 && (v >> (fd->width - 1)) & 1) v |= ~((((sass_u64)1) << fd->width) - 1);
            d = (long)v * (1L << fd->arg);
            t = i * 16 + 16 + d;
            if (t < 0 || t >= n * 16 || t % 16) {
                sprintf(why, "%.100s+0x%lx: pc-relative operand leaves the section (0x%lx)", s->name, i * 16, t);
                return 1;
            }
            p->tgt = (int)(t / 16);
        }
    }
    f->nextid = (int)n;
    return 0;
}

void sp_free(struct sp_func *f)
{
    free(f->v);
    f->v = 0;
}

/* Insert an instruction before position at (0..n).  takes_label: branches
 * to the instruction that was there now reach the new one first.  The new
 * instruction's own tgt, if any, is the id of its target. */
struct sp_ins *sp_insert(struct sp_func *f, int at, const struct sass_insn *in, int takes_label)
{
    struct sp_ins *p;
    if (f->n == f->cap) {
        f->cap = f->cap ? f->cap * 2 : 16;
        f->v = (struct sp_ins *)realloc(f->v, (size_t)f->cap * sizeof *f->v);
    }
    memmove(&f->v[at + 1], &f->v[at], (size_t)(f->n - at) * sizeof *f->v);
    f->n++;
    p = &f->v[at];
    memset(p, 0, sizeof *p);
    p->in = *in;
    p->old = -1;
    p->tgt = -1;
    p->relf = rel_field(in);
    p->id = f->nextid++;
    if (takes_label && at + 1 < f->n) {
        /* the two swap identities: every reference to the old one now finds the new */
        int t = p->id;
        p->id = f->v[at + 1].id;
        f->v[at + 1].id = t;
        p->label_of_old = 1;
    }
    return p;
}

void sp_delete(struct sp_func *f, int at)
{
    memmove(&f->v[at], &f->v[at + 1], (size_t)(f->n - at - 1) * sizeof *f->v);
    f->n--;
}

/* ---- emitting ---- */

struct map {
    long *newoff; /* by old instruction index: its new byte offset, or that of the next survivor */
    long *idpos;  /* by id: the position of the instruction that now has it (ids below oldn: the labels) */
    long oldn;
    long newsize;
};

static long map_off(const struct map *m, long old)
{
    long k = old / 16, r = old % 16;
    if (old < 0) return old;
    if (k >= m->oldn) return m->newsize + (old - m->oldn * 16);
    return m->newoff[k] + r;
}

/* An offset that is a label (a symbol, a branch target in a table): where
 * control that went there goes now, which is an instruction put in front
 * with takes_label where there is one. */
static long map_lab(const struct map *m, long old)
{
    long k = old / 16;
    if (old >= 0 && k < m->oldn && m->idpos[k] >= 0) return m->idpos[k] * 16 + old % 16;
    return map_off(m, old);
}

/* the attributes of a .nv.info.<fn> section: rewrite those that hold code offsets */
static int fix_info(struct cu_sec *s, const struct map *m, char *why)
{
    cu_u64 o = 0;
    while (o + 4 <= s->size) {
        cu_u8 *p = s->data + o;
        unsigned fmt = p[0], attr = p[1], val = p[2] | p[3] << 8, k;
        cu_u8 *q = p + 4;
        o += 4;
        if (fmt != 4) continue;
        if (o + val > s->size) {
            sprintf(why, "%.100s: attribute overruns the section", s->name);
            return 1;
        }
        o += val;
        switch (attr) {
        case 0x1c: /* EXIT_INSTR_OFFSETS */
        case 0x28: /* COOP_GROUP_INSTR_OFFSETS */
        case 0x31: /* INT_WARP_WIDE_INSTR_OFFSETS */
        case 0x1d: /* S2RCTAID_INSTR_OFFSETS */
        case 0x1f: /* LD_CACHEMODE_INSTR_OFFSETS */
        case 0x25: /* ATOM_SYS_INSTR_OFFSETS */
        case 0x27: /* VRC_CTA_INIT... offsets */
            for (k = 0; k + 4 <= val; k += 4) w32(q + k, (cu_u32)map_off(m, (long)r32(q + k)));
            break;
        case 0x44: /* UNUSED_LOAD_BYTE_OFFSET: offset, mask */
            if (val >= 4) w32(q, (cu_u32)map_off(m, (long)r32(q)));
            break;
        case 0x55: /* ANNOTATIONS: (1, offset) pairs are all that has been seen */
            for (k = 0; k + 8 <= val; k += 8) {
                if (r32(q + k) != 1) {
                    sprintf(why, "%.100s: an annotation of kind %u", s->name, r32(q + k));
                    return 1;
                }
                w32(q + k + 4, (cu_u32)map_off(m, (long)r32(q + k + 4)));
            }
            break;
        case 0x34: /* INDIRECT_BRANCH_TARGETS: branch, 0, count, targets */
            for (k = 0; k + 12 <= val;) {
                unsigned cnt = r32(q + k + 8), j;
                w32(q + k, (cu_u32)map_off(m, (long)r32(q + k)));
                k += 12;
                for (j = 0; j < cnt && k + 4 <= val; j++, k += 4) w32(q + k, (cu_u32)map_lab(m, (long)r32(q + k)));
            }
            break;
        case 0x05: case 0x0a: case 0x0f: case 0x11: case 0x12: case 0x17: case 0x19: case 0x1b: case 0x1e: case 0x29:
        case 0x2f: case 0x36: case 0x37: case 0x4a: case 0x4c: case 0x50: case 0x5f: case 0x66: case 0x6b:
            break; /* no code offsets */
        default:
            sprintf(why, "%.100s: attribute 0x%02x is not known to be free of code offsets", s->name, attr);
            return 1;
        }
    }
    return 0;
}

int sp_emit(struct sp_func *f, char *why)
{
    struct cubin *cu = f->cu;
    struct cu_sec *s = &cu->sec[f->sec];
    struct map m;
    long *idpos;
    long i, n, newn;
    cu_u8 *data;
    int k;

    /* the padding: the NOPs at the very end go, and come back as 8 and up to a multiple of 128 bytes */
    n = f->n;
    while (n > 0 && sp_is_nop(&f->v[n - 1].in) && f->v[n - 1].in.stall == 0 && f->v[n - 1].tgt < 0) {
        int id = f->v[n - 1].id, used = 0;
        for (i = 0; i < f->n && !used; i++) used = f->v[i].tgt == id;
        if (used) break;
        n--;
    }
    newn = (n + 7) / 8 * 8 + 8; /* 8 to 15 NOPs: what every section of the corpus has */
    if (newn < 8 || newn > 0x4000000) newn = 8;

    m.oldn = f->oldn;
    m.newsize = newn * 16;
    m.newoff = (long *)malloc((size_t)(f->oldn + 1) * sizeof(long));
    idpos = (long *)malloc((size_t)(f->nextid + 1) * sizeof(long));
    for (i = 0; i <= f->oldn; i++) m.newoff[i] = -1;
    for (i = 0; i < f->nextid; i++) idpos[i] = -1;
    m.idpos = idpos;
    for (i = 0; i < n; i++) {
        idpos[f->v[i].id] = i;
        if (f->v[i].old >= 0) m.newoff[f->v[i].old / 16] = i * 16;
    }
    /* an old instruction that is gone (deleted, or padding): the next survivor */
    {
        long next = newn * 16;
        /* old padding maps onto new padding where there is some */
        for (i = f->oldn - 1; i >= 0; i--) {
            if (m.newoff[i] < 0) m.newoff[i] = next < newn * 16 ? next : (n < newn ? n * 16 : next);
            else next = m.newoff[i];
        }
    }

    data = (cu_u8 *)calloc((size_t)newn, 16);
    for (i = 0; i < newn; i++) {
        sass_u64 lo = NOP_LO, hi = NOP_HI;
        if (i < n) {
            struct sp_ins *p = &f->v[i];
            if (p->tgt >= 0) {
                const struct sass_field *fd = &sass_classes[p->in.cls].f[p->relf];
                long t = p->tgt < f->nextid ? idpos[p->tgt] : -1, d;
                if (t < 0) {
                    sprintf(why, "%.100s: instruction %ld branches to one that is gone", s->name, i);
                    free(data); free(m.newoff); free(idpos);
                    return 1;
                }
                d = (t - i - 1) * 16;
                if (d % (1L << fd->arg)) {
                    sprintf(why, "%.100s: displacement not a multiple of the field's unit", s->name);
                    free(data); free(m.newoff); free(idpos);
                    return 1;
                }
                d /= (1L << fd->arg);
                if (fd->width < 64 && (d >= (1L << (fd->width - 1)) || d < -(1L << (fd->width - 1)))) {
                    sprintf(why, "%.100s: displacement out of range", s->name);
                    free(data); free(m.newoff); free(idpos);
                    return 1;
                }
                p->in.f[p->relf] = (sass_u64)d & (fd->width < 64 ? (((sass_u64)1) << fd->width) - 1 : ~(sass_u64)0);
            }
            sass_encode(&p->in, &lo, &hi);
        }
        w64(data + i * 16, lo);
        w64(data + i * 16 + 8, hi);
    }

    /* the function's attributes */
    for (k = 1; k < cu->nsec; k++) {
        struct cu_sec *t = &cu->sec[k];
        if (t->type == CU_SHT_CUDA_INFO && (t->flags & CU_SHF_INFO_LINK) && (int)t->info == f->sec && t->data)
            if (fix_info(t, &m, why)) {
                free(data); free(m.newoff); free(idpos);
                return 1;
            }
    }
    /* symbols */
    for (k = 1; k < cu->nsec; k++) {
        struct cu_sec *t = &cu->sec[k];
        cu_u64 o;
        if (t->type != CU_SHT_SYMTAB || !t->data) continue;
        for (o = 0; o + 24 <= t->size; o += 24) {
            cu_u8 *y = t->data + o;
            unsigned shndx = y[6] | y[7] << 8;
            long v, e;
            if ((int)shndx != f->sec) continue;
            v = (long)r64(y + 8);
            e = v + (long)r64(y + 16);
            w64(y + 8, (cu_u64)map_lab(&m, v));
            if (r64(y + 16)) w64(y + 16, (cu_u64)(map_lab(&m, e) - map_lab(&m, v)));
        }
    }
    /* relocations */
    for (k = 1; k < cu->nsec; k++) {
        struct cu_sec *t = &cu->sec[k], *symtab, *tgt;
        cu_u64 o, ent;
        if ((t->type != CU_SHT_RELA && t->type != CU_SHT_REL) || !t->data) continue;
        if (t->link >= (cu_u32)cu->nsec || t->info >= (cu_u32)cu->nsec) continue;
        ent = t->type == CU_SHT_RELA ? 24 : 16;
        symtab = &cu->sec[t->link];
        tgt = &cu->sec[t->info];
        for (o = 0; o + ent <= t->size; o += ent) {
            cu_u8 *r = t->data + o;
            cu_u32 sym = r32(r + 12);
            int into = 0;
            if ((int)t->info == f->sec) w64(r, (cu_u64)map_off(&m, (long)r64(r)));
            if (symtab->data && (cu_u64)sym * 24 + 24 <= symtab->size) {
                const cu_u8 *y = symtab->data + (cu_u64)sym * 24;
                into = (int)(y[6] | y[7] << 8) == f->sec;
            }
            if (!into) continue;
            if (t->type == CU_SHT_RELA) {
                /* symbol + addend: the symbol has been moved above, the addend is a distance from it;
                 * symbols seen are section starts and function starts at 0 */
                long a = (long)r64(r + 16);
                if (a) w64(r + 16, (cu_u64)map_lab(&m, a));
                /* .debug_frame: initial_location (relocated), then the range */
                if (strcmp(tgt->name, ".debug_frame") == 0 && tgt->data && r64(r) + 16 <= tgt->size &&
                    (long)r64(tgt->data + r64(r) + 8) == f->oldsize)
                    w64(tgt->data + r64(r) + 8, (cu_u64)m.newsize);
            }
        }
    }

    free(s->data);
    s->data = data;
    s->size = (cu_u64)newn * 16;
    free(m.newoff);
    free(idpos);
    return 0;
}

/* ---- the passes ---- */

static void make_nop(struct sass_insn *in, unsigned stall)
{
    sass_decode(NOP_LO, NOP_HI, in);
    in->stall = stall;
    in->noyield = stall >= 1 && stall <= 11;
}

/* the last instruction of the function's body: what follows is the BRA to
 * itself and the padding */
static int body_end(const struct sp_func *f)
{
    int n = f->n;
    while (n > 0 && sp_is_nop(&f->v[n - 1].in)) n--;
    if (n > 0 && f->v[n - 1].relf >= 0 && f->v[n - 1].tgt == f->v[n - 1].id) n--;
    return n;
}

static int pass_func(const char *pass, struct sp_func *f, char *why)
{
    int i, end;
    if (!strcmp(pass, "id")) return 0;
    end = body_end(f);
    if (!strcmp(pass, "drain") || !strcmp(pass, "noreuse") || !strcmp(pass, "stall15")) {
        /* same-length edits of the scheduling fields */
        for (i = 0; i < end; i++) {
            struct sass_insn *in = &f->v[i].in;
            if (in->cls < 0) continue;
            if (in->noyield) in->ex = 0;
            if (!strcmp(pass, "drain")) {
                in->stall = 0;
                in->noyield = 0;
            } else if (!strcmp(pass, "stall15") && in->stall) {
                in->stall = 15;
                in->noyield = 0;
            }
        }
        return 0;
    }
    if (!strncmp(pass, "nop", 3)) {
        /* nop1 / nop0: a NOP (stall 1 / drain) before every instruction of
         * the body, alternately taking over the label of the instruction
         * it precedes; nopk1: the same, reuse flags of the instruction
         * before left alone */
        int keep = pass[3] == 'k';
        unsigned stall = (unsigned)atoi(pass + 3 + keep);
        struct sass_insn nop;
        make_nop(&nop, stall);
        /* (built in one go: sp_insert one at a time is quadratic) */
        {
            struct sp_ins *nv = (struct sp_ins *)calloc((size_t)(f->n + end + 1), sizeof *nv);
            int k = 0;
            for (i = 0; i < f->n; i++) {
                if (i < end) {
                    struct sp_ins *p = &nv[k++];
                    p->in = nop;
                    p->old = -1;
                    p->tgt = p->relf = -1;
                    p->id = f->nextid++;
                    if ((i & 1) || i == 0) { /* the NOP takes the label (the function's first always) */
                        int t = p->id;
                        p->id = f->v[i].id;
                        f->v[i].id = t;
                    }
                    if (!keep && i > 0 && f->v[i - 1].in.cls >= 0 && f->v[i - 1].in.noyield) nv[k - 2].in.ex = 0;
                }
                nv[k++] = f->v[i];
            }
            free(f->v);
            f->v = nv;
            f->n = k;
            f->cap = k + 1;
        }
        return 0;
    }
    if (!strncmp(pass, "clob", 4)) {
        /* The check of roles.c and flow.c on the device: before every
         * instruction, a MOV of a junk constant into a register that data
         * flow says nothing wants there (one the function uses elsewhere).
         * clob: the MOV waits on every barrier and has stall 1;
         * clobd: it and the instruction before it drain (usched 0). */
        struct sf_flow w;
        struct sass_insn mov;
        struct sf_set used;
        struct sp_ins *nv;
        int k = 0, q, x, rd = -1, imm = -1, drain = pass[4] == 'd';
        unsigned rot = 0;
        long nput = 0, lo_ = -1, hi_ = -1;
        if (getenv("SASS_CLOB_RANGE")) sscanf(getenv("SASS_CLOB_RANGE"), "%ld:%ld", &lo_, &hi_);
        sass_decode(0x0000000100067802ul, 0x000fe20000000f00ul, &mov);
        if (mov.cls < 0) {
            strcpy(why, "no class for MOV R, imm");
            return 1;
        }
        for (q = 0; q < sass_classes[mov.cls].nf; q++) {
            if (sass_classes[mov.cls].f[q].kind == SASS_K_REG && mov.f[q] == 6) rd = q;
            if (sass_classes[mov.cls].f[q].kind != SASS_K_REG && mov.f[q] == 1 && sass_classes[mov.cls].f[q].width == 32) imm = q;
        }
        if (rd < 0 || imm < 0) {
            strcpy(why, "MOV R, imm: fields not found");
            return 1;
        }
        mov.wait = 0x3f;
        mov.ex = 0;
        sf_build(&w, f);
        memset(&used, 0, sizeof used);
        for (i = 0; i < f->n; i++) {
            for (q = 0; q < w.ru[i].nd; q++) sf_add(&used, &w.ru[i].def[q]);
            for (q = 0; q < w.ru[i].nu; q++) sf_add(&used, &w.ru[i].use[q]);
        }
        nv = (struct sp_ins *)calloc((size_t)(f->n + end + 1), sizeof *nv);
        for (i = 0; i < f->n; i++) {
            if (i < end) {
                /* wanted on entry to i: (wanted after i, less what i writes) and what i reads */
                struct sf_set in_ = w.live_out[i];
                const struct sass_ru *ru = &w.ru[i];
                int pick = -1;
                if (ru->flags & (SASS_RU_UNSURE | SASS_RU_CALL | SASS_RU_RET)) memset(&in_, 0xff, sizeof in_);
                else {
                    if (!(ru->flags & SASS_RU_COND))
                        for (q = 0; q < ru->nd; q++) {
                            struct sass_reg one;
                            for (x = 0; x < ru->def[q].w; x++) {
                                one = ru->def[q];
                                one.n = (unsigned char)(one.n + x);
                                one.w = 1;
                                if (one.kind == SASS_RK_R) in_.r[one.n >> 6] &= ~((sass_u64)1 << (one.n & 63));
                            }
                        }
                    for (q = 0; q < ru->nu; q++) sf_add(&in_, &ru->use[q]);
                }
                for (q = 0; q < 255 && pick < 0; q++) {
                    x = (int)((q + rot) % 255);
                    if (x == 1) continue; /* the stack pointer */
                    if (((used.r[x >> 6] >> (x & 63)) & 1) && !((in_.r[x >> 6] >> (x & 63)) & 1)) pick = x;
                }
                rot += 7;
                if (pick >= 0) {
                    struct sp_ins *p = &nv[k++];
                    int t;
                    p->in = mov;
                    p->in.f[rd] = (sass_u64)pick;
                    p->in.f[imm] = 0xdead0000u + (unsigned)(i & 0xffff);
                    if (drain) {
                        p->in.stall = 0;
                        p->in.noyield = 0;
                    }
                    if (lo_ >= 0 && (i < lo_ || i >= hi_)) {
                        k--; /* SASS_CLOB_RANGE=lo:hi: only before those instructions (to find a failure) */
                        goto skip;
                    }
                    p->old = -1;
                    p->tgt = p->relf = -1;
                    p->id = f->nextid++;
                    t = p->id;
                    p->id = f->v[i].id;
                    f->v[i].id = t;
                    nput++;
                    if (k >= 2 && nv[k - 2].in.cls >= 0) {
                        if (nv[k - 2].in.noyield) nv[k - 2].in.ex = 0;
                        if (drain) {
                            nv[k - 2].in.stall = 0;
                            nv[k - 2].in.noyield = 0;
                        }
                    }
                }
            }
        skip:
            nv[k++] = f->v[i];
        }
        sf_free(&w);
        free(f->v);
        f->v = nv;
        f->n = k;
        f->cap = k + 1;
        f->nput += nput;
        return 0;
    }
    sprintf(why, "no pass called %.60s", pass);
    return 1;
}

int sp_run(const char *pass, const unsigned char *img, size_t len, unsigned char **out, size_t *olen, char *why)
{
    struct cubin c;
    int i, r = 0, did = 0;
    long nput = 0;
    *out = 0;
    *olen = 0;
    if (cubin_read(img, len, &c, why)) return 1;
    for (i = 1; i < c.nsec && !r; i++) {
        struct cu_sec *s = &c.sec[i];
        struct sp_func f;
        if (s->type != CU_SHT_PROGBITS || !(s->flags & CU_SHF_EXEC) || (s->flags & CU_SHF_MERC) || !s->size) continue;
        r = sp_lift(&c, i, &f, why);
        if (!r) r = pass_func(pass, &f, why);
        nput += f.nput;
        if (!r) r = sp_emit(&f, why);
        sp_free(&f);
        did++;
    }
    if (!r && cubin_layout(&c, why)) r = 1;
    if (!r) {
        *olen = cubin_write(&c, out);
        if (!*out) {
            strcpy(why, "out of memory");
            r = 1;
        } else if (!strcmp(pass, "id") && !getenv("SASS_ID_LOOSE") && (*olen != len || memcmp(*out, img, len))) {
            strcpy(why, "the identity pass changed the file");
            free(*out);
            *out = 0;
            r = 1;
        }
    }
    cubin_free(&c);
    (void)did;
    if (!r && getenv("SASS_LOG") && nput) fprintf(stderr, "sass pass %s: %ld instructions put in\n", pass, nput);
    return r;
}

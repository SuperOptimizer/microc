/* pxpass.c - our own code into ptxas's container (docs/sass-sm120.md, stage 3).
 *
 * The driver has compiled and linked PTX into a cubin: every section, attribute and symbol a loadable module
 * needs is there.  For each kernel of the PTX our front end takes (px_parse, px_isel, px_ra), its text is
 * assembled (px_asm) and put in place of ptxas's code:
 *
 *   LDC R1, c[0x0][0x37c]            the frame pointer
 *   LDCU.64 UR4, c[0x0][0x358]       if global memory is touched
 *   ... the instructions selected ...
 *   BRA to itself                    what ptxas ends every function with
 *
 * every instruction waits for all before it (stall 0, yield, no barriers, no reuse: section 4 of the
 * document).  What describes the code is made again: the function symbol's size, EIATTR_REGCOUNT (the
 * registers used + 3, or what ptxas had if that is more), EIATTR_EXIT_INSTR_OFFSETS from our EXITs,
 * EIATTR_COOP_GROUP_INSTR_OFFSETS / _MASK_REGIDS from our SHFL, REDUX, MATCH and VOTE,
 * EIATTR_INT_WARP_WIDE_INSTR_OFFSETS from our REDUX and VOTEU; the other attributes that held offsets into
 * ptxas's code (indirect branch targets, annotations, unused load bytes) go, and so do the relocations that
 * applied to it.  The rest of the container (parameters, constants, shared memory, frame size) is ptxas's. */
#include "pass.h"
#include "sched.h"
#include "px.h"
#include "px_isel.h"
#include "px_asm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void w32(cu_u8 *p, cu_u32 v)
{
    p[0] = (cu_u8)v;
    p[1] = (cu_u8)(v >> 8);
    p[2] = (cu_u8)(v >> 16);
    p[3] = (cu_u8)(v >> 24);
}

static void say(const char *name, const char *what)
{
    const char *fn = getenv("SASS_PXLOG");
    fprintf(stderr, "px: %s: %s\n", name, what);
    if (fn && fn[0]) {
        FILE *f = fopen(fn, "a");
        if (f) {
            fprintf(f, "px: %s: %s\n", name, what);
            fclose(f);
        }
    }
}

static int in_list(const char *list, const char *name)
{
    size_t n = strlen(name);
    const char *p = list;
    while (p && *p) {
        const char *e = strchr(p, ',');
        size_t k = e ? (size_t)(e - p) : strlen(p);
        if (k == n && !memcmp(p, name, n)) return 1;
        p = e ? e + 1 : 0;
    }
    return 0;
}

static int starts(const struct sass_insn *in, const char *pre)
{
    return in->cls >= 0 && !strncmp(sass_classes[in->cls].name, pre, strlen(pre));
}

static void drain(struct sass_insn *in)
{
    in->pm = 0;
    in->stall = 0;
    in->noyield = 0;
    in->wbar = 7;
    in->rbar = 7;
    in->wait = 0;
    in->ex = 0;
}

/* one attribute of format 4 appended to a buffer */
static cu_u8 *put_attr(cu_u8 *q, unsigned attr, const cu_u32 *v, int n)
{
    int i;
    q[0] = 4;
    q[1] = (cu_u8)attr;
    q[2] = (cu_u8)(n * 4);
    q[3] = (cu_u8)((n * 4) >> 8);
    q += 4;
    for (i = 0; i < n; i++, q += 4) w32(q, v[i]);
    return q;
}

/* The attributes of the function: those that are lists of code offsets are written again from f's
 * instructions, the others stay. */
static int new_info(struct sp_func *f, char *why)
{
    struct cubin *cu = f->cu;
    int k, i;
    for (k = 1; k < cu->nsec; k++) {
        struct cu_sec *t = &cu->sec[k];
        cu_u8 *nd, *q;
        cu_u64 o = 0;
        cu_u32 *offs;
        int nx = 0, nc = 0, nw = 0, done = 0;
        if (t->type != CU_SHT_CUDA_INFO || !(t->flags & CU_SHF_INFO_LINK) || (int)t->info != f->sec || !t->data) continue;
        offs = (cu_u32 *)malloc((size_t)(f->n + 1) * 3 * sizeof *offs);
        for (i = 0; i < f->n; i++) {
            const struct sass_insn *in = &f->v[i].in;
            if (starts(in, "EXIT")) offs[nx++] = (cu_u32)i * 16;
        }
        for (i = 0; i < f->n; i++) {
            const struct sass_insn *in = &f->v[i].in;
            if (starts(in, "SHFL") || starts(in, "REDUX") || starts(in, "MATCH") || (starts(in, "VOTE") && !starts(in, "VOTEU")))
                offs[f->n + 1 + nc++] = (cu_u32)i * 16;
            if (starts(in, "REDUX") || starts(in, "VOTEU")) offs[2 * (f->n + 1) + nw++] = (cu_u32)i * 16;
        }
        if ((nx > nc ? nx : nc) * 4 > 0xffff) {
            free(offs);
            sprintf(why, "%.100s: too many offsets for one attribute", t->name);
            return 1;
        }
        nd = (cu_u8 *)malloc((size_t)t->size + (size_t)(nx + 2 * nc + nw) * 4 + 64);
        q = nd;
        while (o + 4 <= t->size) {
            const cu_u8 *p = t->data + o;
            unsigned fmt = p[0], attr = p[1], val = p[2] | p[3] << 8;
            cu_u64 len = 4 + (fmt == 4 ? (cu_u64)val : 0);
            int drop = 0;
            if (o + len > t->size) {
                free(offs);
                free(nd);
                sprintf(why, "%.100s: attribute overruns the section", t->name);
                return 1;
            }
            if (fmt == 4) switch (attr) {
                case 0x1c: /* EXIT_INSTR_OFFSETS: ours, where ptxas's stood */
                    q = put_attr(q, 0x1c, offs, nx);
                    if (nc) {
                        cu_u32 *ones = (cu_u32 *)malloc((size_t)nc * sizeof *ones);
                        for (i = 0; i < nc; i++) ones[i] = 0xffffffffu;
                        q = put_attr(q, 0x28, offs + f->n + 1, nc);
                        q = put_attr(q, 0x29, ones, nc);
                        free(ones);
                    }
                    if (nw) q = put_attr(q, 0x31, offs + 2 * (f->n + 1), nw);
                    done = 1;
                    drop = 1;
                    break;
                case 0x28: case 0x29: case 0x31: /* made again above */
                case 0x34: case 0x55: case 0x44: /* about ptxas's code */
                case 0x1d: case 0x1f: case 0x25: case 0x27:
                    drop = 1;
                    break;
                default:
                    break;
                }
            if (!drop) {
                memcpy(q, p, (size_t)len);
                q += len;
            }
            o += len;
        }
        free(offs);
        if (!done) {
            free(nd);
            sprintf(why, "%.100s: no EIATTR_EXIT_INSTR_OFFSETS to replace", t->name);
            return 1;
        }
        free(t->data);
        t->data = nd;
        t->size = (cu_u64)(q - nd);
    }
    return 0;
}

/* the relocations that applied to the old code: none of it is left */
static void drop_relocs(struct sp_func *f)
{
    struct cubin *cu = f->cu;
    int k;
    for (k = 1; k < cu->nsec; k++) {
        struct cu_sec *t = &cu->sec[k];
        if ((t->type == CU_SHT_RELA || t->type == CU_SHT_REL) && (int)t->info == f->sec) t->size = 0;
    }
}

static int push(struct sp_func *f, const char *line, int target, char *why)
{
    struct sp_ins *p;
    const char *err = 0;
    if (f->n == f->cap) {
        f->cap = f->cap * 2 + 64;
        f->v = (struct sp_ins *)realloc(f->v, (size_t)f->cap * sizeof *f->v);
    }
    p = &f->v[f->n];
    memset(p, 0, sizeof *p);
    if (!px_asm(line, (sass_u64)f->n * 16, &p->in, &err)) {
        sprintf(why, "not assembled: %.120s (%.80s)", line, err ? err : "?");
        return 1;
    }
    drain(&p->in);
    p->id = f->n;
    p->old = -1;
    p->tgt = target; /* a label's number for now */
    p->relf = sp_rel_field(&p->in);
    if (target >= 0 && p->relf < 0) {
        sprintf(why, "a target on an instruction without one: %.120s", line);
        return 1;
    }
    if (target == -1) p->relf = -1;
    f->n++;
    return 0;
}

/* The function's instructions into f (fresh).  0, or 1 and why. */
static int build(struct sp_func *f, const struct px_mfunc *o, char *why)
{
    char line[PX_MTEXT + 120];
    int *lab = (int *)malloc((size_t)(o->nlab + 1) * sizeof *lab);
    int j, r = 0;
    for (j = 0; j <= o->nlab; j++) lab[j] = -1;
    r = push(f, "LDC R1, c[0x0][0x37c]", -1, why);
    if (!r && o->uses_desc) r = push(f, "LDCU.64 UR4, c[0x0][0x358]", -1, why);
    /* (a control: with SASS_PX_EXIT our kernels return at once, and what tests them must fail) */
    if (!r && getenv("SASS_PX_EXIT")) r = push(f, "EXIT", -1, why);
    for (j = 0; j < o->ni && !r; j++) {
        const struct px_minsn *mi = &o->i[j];
        int n;
        if (mi->label >= 0) {
            if (mi->label >= o->nlab) {
                sprintf(why, "label %d of %d", mi->label, o->nlab);
                r = 1;
                break;
            }
            lab[mi->label] = f->n;
        }
        if (!mi->text[0]) continue;
        n = px_mprint_phys(o, mi, line);
        if (mi->target >= 0) {
            /* " .L<n>" at the end: any address will do, the target is set when the labels are known */
            char *d = strrchr(line, '.');
            if (!d || d[1] != 'L' || d + 2 > line + n) {
                sprintf(why, "a branch without a label: %.120s", line);
                r = 1;
                break;
            }
            sprintf(d, "0x%x", (unsigned)f->n * 16 + 16);
        }
        r = push(f, line, mi->target, why);
    }
    if (!r) {
        /* the end: a label here is the BRA to itself */
        sprintf(line, "BRA 0x%x", (unsigned)f->n * 16);
        r = push(f, line, -2, why);
    }
    for (j = 0; j < f->n && !r; j++) {
        struct sp_ins *p = &f->v[j];
        if (p->tgt == -2) {
            p->tgt = p->id;
        } else if (p->tgt >= 0) {
            int l = p->tgt < o->nlab ? lab[p->tgt] : -1;
            if (l < 0) {
                sprintf(why, "label %d is nowhere", p->tgt);
                r = 1;
            } else {
                p->tgt = l < f->n ? l : f->n - 1;
            }
        }
    }
    free(lab);
    return r;
}

static int find_text(const struct cubin *cu, const char *name)
{
    int i;
    for (i = 1; i < cu->nsec; i++) {
        const struct cu_sec *s = &cu->sec[i];
        if (s->type == CU_SHT_PROGBITS && (s->flags & CU_SHF_EXEC) && !(s->flags & CU_SHF_MERC) && s->size &&
            !strncmp(s->name, ".text.", 6) && !strcmp(s->name + 6, name))
            return i;
    }
    return -1;
}

int sp_run_px(const char *const *text, int ntext, const unsigned char *img, size_t len, unsigned char **out,
              size_t *olen, char *why)
{
    struct cubin c;
    int a, i, r = 0;
    const char *only = getenv("SASS_PX_ONLY"), *skip = getenv("SASS_PX_SKIP");
    *out = 0;
    *olen = 0;
    if (cubin_read(img, len, &c, why)) return 1;
    for (a = 0; a < ntext && !r; a++) {
        const char *err = 0;
        struct px_module *m = px_parse(text[a], strlen(text[a]), &err);
        if (!m) {
            char b[200];
            sprintf(b, "kept (the PTX is not parsed: %.150s)", err ? err : "?");
            say("(module)", b);
            continue;
        }
        for (i = 0; i < m->nfn && !r; i++) {
            const struct px_func *fn = &m->fn[i];
            struct px_mfunc *o;
            struct sp_func f;
            char b[400], w2[256];
            int sec, rc, old;
            if (!fn->defined || !fn->entry) continue;
            sec = find_text(&c, fn->name);
            if (sec < 0) {
                say(fn->name, "kept (no code section of that name)");
                continue;
            }
            if ((only && only[0] && !in_list(only, fn->name)) || (skip && in_list(skip, fn->name))) {
                say(fn->name, "kept (SASS_PX_ONLY / SASS_PX_SKIP)");
                continue;
            }
            err = 0;
            o = px_isel(m, fn, &err);
            if (!o) {
                sprintf(b, "kept (%.300s)", err ? err : "not selected");
                say(fn->name, b);
                continue;
            }
            if (!px_ra(o, &err)) {
                sprintf(b, "kept (%.300s)", err ? err : "no registers");
                say(fn->name, b);
                px_mfree(o);
                continue;
            }
            memset(&f, 0, sizeof f);
            f.cu = &c;
            f.sec = sec;
            f.fresh = 1;
            f.oldsize = (long)c.sec[sec].size;
            f.oldn = (int)(c.sec[sec].size / 16);
            w2[0] = 0;
            if (build(&f, o, w2)) {
                sprintf(b, "kept (%.300s)", w2);
                say(fn->name, b);
                sp_free(&f);
                px_mfree(o);
                continue;
            }
            f.nextid = f.n > f.oldn ? f.n : f.oldn;
            if (getenv("SASS_PX_SCHED")) {
                /* stall counts for arithmetic (sched.c) instead of the drain everywhere */
                long ns = 0;
                f.nextid = f.n;
                ss_schedule(&f, &ns);
                f.nextid = f.n > f.oldn ? f.n : f.oldn;
            }
            old = sp_regcount(&f);
            rc = o->nregs + 3;
            if (rc < old) rc = old;
            if (rc > 255) {
                say(fn->name, "kept (more than 252 registers)");
                sp_free(&f);
                px_mfree(o);
                continue;
            }
            /* from here on the container is changed: a failure is the module's */
            if (sp_set_regcount(&f, rc)) {
                sprintf(why, "%.100s: no EIATTR_REGCOUNT", fn->name);
                r = 1;
            }
            if (!r) r = new_info(&f, why);
            if (!r) {
                int ni = f.n;
                drop_relocs(&f);
                r = sp_emit(&f, why);
                if (!r) {
                    sprintf(b, "ours, %d instructions", ni);
                    say(fn->name, b);
                }
            }
            sp_free(&f);
            px_mfree(o);
        }
        px_free(m);
    }
    if (!r && cubin_layout(&c, why)) r = 1;
    if (!r) {
        *olen = cubin_write(&c, out);
        if (!*out) {
            strcpy(why, "out of memory");
            r = 1;
        }
    }
    cubin_free(&c);
    return r;
}

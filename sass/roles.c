/* roles.c - which registers an instruction reads and writes.
 *
 * The class tables say how an instruction is spelled, not what it does.
 * This file adds the part of the meaning that data flow needs: for one
 * decoded instruction, the registers (R, UR, P, UP) it uses and defines,
 * with how many consecutive registers each operand covers.
 *
 * Roles come from where a field sits in the word, which is uniform across
 * the instruction set (confirmed by sasstool live over the corpus, see
 * docs/sass-sm120.md):
 *     bits 16..23            destination register
 *     bits 24.., 32.., 64..  source registers a, b, c
 *     bits 81..83, 84..86    destination predicates
 *     other predicate enums  source predicates
 * with the exceptions listed in nodest[] (stores: the field at 16 is data).
 * Widths come from the mnemonic's modifiers (.64, .WIDE, D..., sizes of
 * loads and stores, conversions).
 *
 * An instruction this file is not sure about sets SASS_RU_UNSURE: nothing
 * that moves registers may touch a function that has one. */
#include "roles.h"
#include <stdlib.h>
#include <string.h>

static unsigned char cur_pos; /* the first bit of the field being looked at */

static void add(struct sass_reg *v, int *n, int max, int kind, unsigned num, int w)
{
    unsigned lim = kind == SASS_RK_R || kind == SASS_RK_UR ? 255 : 7;
    if (num >= lim) return; /* RZ, URZ, PT */
    if (*n >= max) return;
    v[*n].kind = (unsigned char)kind;
    v[*n].n = (unsigned char)num;
    v[*n].w = (unsigned char)w;
    v[*n].pos = cur_pos;
    (*n)++;
}

static int has(const char *mn, const char *tok)
{
    /* tok as a whole dot-separated part of mn */
    size_t l = strlen(tok);
    const char *p = mn;
    while ((p = strstr(p, tok)) != 0) {
        if ((p == mn || p[-1] == '.') && (p[l] == 0 || p[l] == '.')) return 1;
        p += l;
    }
    return 0;
}

static int base_is(const char *mn, const char *b)
{
    size_t l = strlen(b);
    return strncmp(mn, b, l) == 0 && (mn[l] == 0 || mn[l] == '.');
}

/* mnemonics whose field at bits 16..23, if any, is not a destination */
static const char *const nodest[] = {"ST", "STG", "STL", "STS", "STSM", "REDG", "RED", "REDS", "LDGSTS", "BMOV_TO_B", 0};

/* does the template print ".64" straight after field idx? (an address) */
static int addr64(const struct sass_class *c, int idx)
{
    char key[16];
    const char *p;
    int n = 0, t = idx;
    key[n++] = '{';
    if (t >= 10) key[n++] = (char)('0' + t / 10);
    key[n++] = (char)('0' + t % 10);
    key[n++] = '}';
    key[n] = 0;
    for (p = c->fmt; (p = strstr(p, key)) != 0; p += n)
        if (strncmp(p + n, ".64", 3) == 0) return 1;
    return 0;
}

/* the register field the template prints last (the addend of a multiply-add,
 * wherever the encoding puts it) */
/* the 64-bit addend of IMAD.WIDE / IMAD.HI: the last operand, when it is a register (IMAD.WIDE R, R, R, c[0x0][0x160]
   has none: its register at bit 64 is b, 32 bits - taken as a pair, ptxas's "gap" of 1 to the register after b, never
   read, stood in the scheduler's fallback for every IMAD.WIDE's addend) */
static int last_reg(const struct sass_class *c)
{
    const char *p;
    int best = -1;
    for (p = c->fmt; *p; p++) {
        int n = 0;
        const char *q = p + 1;
        if (*p != '{' || *q < '0' || *q > '9') continue;
        while (*q >= '0' && *q <= '9') n = n * 10 + (*q++ - '0');
        if (*q != '}' || n >= c->nf) continue;
        if (c->f[n].kind == SASS_K_REG || c->f[n].kind == SASS_K_UREG) best = n;
        else if (c->f[n].kind == SASS_K_HEX || c->f[n].kind == SASS_K_SHEX || c->f[n].kind == SASS_K_DEC ||
                 c->f[n].kind == SASS_K_F32)
            best = -1;
    }
    return best;
}

static int size_tok(const char *mn)
{
    if (has(mn, "256")) return 4; /* per register operand: there are two */
    if (has(mn, "128")) return 4;
    if (has(mn, "64")) return 2;
    return 1;
}

static void roles_of(const struct sass_insn *in, struct sass_ru *o)
{
    const struct sass_class *c;
    char text[256], mn[96];
    const char *t;
    int i, dw = 1, sw = 1, cw = 1, bw = 1, aw = 1, ow = 1, isnodest = 0, data16 = 0, wide_last = -1, maydef = 0, allp = 0;
    size_t l;
    unsigned pmask = 0x7f;

    memset(o, 0, sizeof *o);
    if (in->cls < 0) {
        o->flags = SASS_RU_UNSURE;
        return;
    }
    c = &sass_classes[in->cls];
    sass_print(in, 0, text);
    t = text;
    if (*t == '@') {
        t = strchr(t, ' ');
        t = t ? t + 1 : text;
    }
    l = strcspn(t, " ");
    if (l >= sizeof mn) l = sizeof mn - 1;
    memcpy(mn, t, l);
    mn[l] = 0;

    cur_pos = 12;
    if (in->pg != 7) {
        add(o->use, &o->nu, SASS_MAXUSE, (c->flags & SASS_CF_UGUARD) ? SASS_RK_UP : SASS_RK_P, in->pg, 1);
        o->flags |= SASS_RU_COND;
    }

    for (i = 0; nodest[i]; i++)
        if (base_is(mn, nodest[i])) isnodest = 1;

    /* widths: dw destination, aw / bw / cw the sources at 24 / 32 / 64, sw default source */
    if (base_is(mn, "DADD") || base_is(mn, "DMUL") || base_is(mn, "DFMA")) dw = aw = bw = cw = 2;
    else if (base_is(mn, "DSETP")) aw = bw = cw = 2;
    else if (base_is(mn, "IMAD") || base_is(mn, "UIMAD")) {
        if (has(mn, "WIDE")) {
            dw = 2;
            wide_last = last_reg(c);
        } else if (has(mn, "HI")) {
            /* the high word of a * b + c with c a 64-bit pair (found on the
             * device: sasstool pass clobd broke tests/cuda/prange.cu) */
            wide_last = last_reg(c);
        }
    } else if (base_is(mn, "IADD") || base_is(mn, "UIADD3") || base_is(mn, "MOV") || base_is(mn, "UMOV") ||
               base_is(mn, "SEL") || base_is(mn, "USEL")) {
        if (has(mn, "64")) dw = aw = bw = cw = 2;
    } else if (base_is(mn, "ISETP") || base_is(mn, "UISETP") || base_is(mn, "IMNMX") || base_is(mn, "MATCH")) {
        if (has(mn, "S64") || has(mn, "U64")) {
            aw = bw = cw = 2;
            if (base_is(mn, "IMNMX")) dw = 2;
        }
    } else if (base_is(mn, "LD") || base_is(mn, "LDG") || base_is(mn, "LDL") || base_is(mn, "LDS") ||
               base_is(mn, "LDC") || base_is(mn, "LDCU") || base_is(mn, "LDSM")) {
        dw = size_tok(mn);
        if (base_is(mn, "LDSM")) {
            /* LDSM.16.M88.4: the last modifier is the number of registers (1, 2 or 4 matrices' worth) */
            size_t n = strlen(mn);
            dw = n >= 2 && mn[n - 2] == '.' && (mn[n - 1] == '4' || mn[n - 1] == '2') ? mn[n - 1] - '0' : 1;
        }
        if (has(mn, "256")) data16 = 2; /* two destinations, at 64 and at 16 */
    } else if (base_is(mn, "ST") || base_is(mn, "STG") || base_is(mn, "STL") || base_is(mn, "STS")) {
        bw = size_tok(mn);
        if (has(mn, "256")) data16 = 1; /* two data registers, at 32 and at 16 */
    } else if (base_is(mn, "REDG") || base_is(mn, "RED") || base_is(mn, "ATOM") || base_is(mn, "ATOMG") || base_is(mn, "ATOMS")) {
        /* (RED: Ampere / Ada's REDG - its 64-bit data a register pair too) */
        if (has(mn, "64") || has(mn, "F64") || has(mn, "S64") || has(mn, "U64")) dw = bw = cw = 2;
    } else if (base_is(mn, "F2I")) {
        if (has(mn, "S64") || has(mn, "U64")) dw = 2;
        if (has(mn, "F64")) sw = 2;
    } else if (base_is(mn, "I2F")) {
        if (has(mn, "F64")) dw = 2;
        if (has(mn, "S64") || has(mn, "U64")) sw = 2;
    } else if (base_is(mn, "FRND")) {
        if (has(mn, "F64")) dw = sw = 2;
    } else if (base_is(mn, "F2F")) {
        /* F2F.<to>.<from> */
        const char *p = strstr(mn, "F64");
        if (p) {
            if (strstr(p + 3, ".F") || strstr(p + 3, ".BF")) dw = 2; /* F64 first: the result */
            else sw = 2;
        }
    } else if (base_is(mn, "HMMA") || base_is(mn, "QMMA") || base_is(mn, "IMMA") || base_is(mn, "OMMA") ||
               base_is(mn, "DMMA")) {
        /* tensor operations: fragments of 1 to 4 registers depending on the
         * shape.  Not worked out per shape: every register operand is taken
         * as 4 wide when read, and the result as 4 wide and as leaving the
         * old values wanted (it ends no range). */
        dw = aw = bw = cw = ow = 4; /* (ow: the scale operands of OMMA / QMMA: ptxas has an OMMA wait for a load of
                                       the fourth register from the one it names) */
        /* (the dense block-scaled products of 64 and 32 columns: b is two registers and each scale operand one, as
           PTX has them - ultra's kernels hand four b fragments out of one LDS.128 and the scales out of
           neighbouring registers, and four wide every product seemed to read what the next one's operands
           were being made in. SASS_ROLES_MMA4: four wide as before) */
        if ((!strncmp(mn, "OMMA.SF.16864.", 14) || !strncmp(mn, "QMMA.SF.16832.", 14)) && !getenv("SASS_ROLES_MMA4")) {
            bw = 2;
            ow = 1;
        }
        /* (the dense m16n8k16 f16 / bf16, m16n8k32 8-bit and m16n8k8 tf32 products: b is two registers too - taken as
           four, ptxas's "gaps" to the two it never reads (1 and 2) were in the tables as reads, and HMMA's b was held
           for loads of the next fragment) */
        if ((!strncmp(mn, "HMMA.16816.", 11) || !strncmp(mn, "QMMA.16832.", 11) || !strncmp(mn, "IMMA.16832.", 11) ||
             (!strncmp(mn, "HMMA.1688.", 10) && has(mn, "TF32"))) && !getenv("SASS_ROLES_MMA4"))
            bw = 2;
        /* (the sparse products without scales: the metadata at 40 is one register) */
        if (!strncmp(mn, "HMMA.SP.", 8) || !strncmp(mn, "QMMA.SP.", 8))
            ow = 1;
        maydef = 1;
    } else if (base_is(mn, "LDTM")) {
        /* tcgen05.ld: .xN of the shape's registers each (32x32b, 16x64b, 16x32bx2 one, 16x128b two, 16x256b
           four); .PACK16BIT taken as unpacked (a register too many is only a dependence too many) */
        const char *x = strstr(mn, ".x");
        dw = x ? atoi(x + 2) : 1;
        if (has(mn, "16dp128bit")) dw *= 2;
        if (has(mn, "16dp256bit")) dw *= 4;
        if (dw < 1) dw = 1;
    } else if (base_is(mn, "CS2R")) {
        dw = 2; /* 64 bits unless .32 */
        maydef = 1;
    } else if (base_is(mn, "P2R") || base_is(mn, "UP2UR")) {
        allp = base_is(mn, "P2R") ? 1 : 2; /* reads every predicate */
    } else if (base_is(mn, "R2P") || base_is(mn, "UR2UP")) {
        allp = base_is(mn, "R2P") ? 3 : 4; /* may write every predicate */
        maydef = 1;
    } else if (base_is(mn, "CALL") || base_is(mn, "RET") || base_is(mn, "BRX") || base_is(mn, "BRXU") ||
               base_is(mn, "JMX") || base_is(mn, "CS2UR")) {
        o->flags |= SASS_RU_UNSURE;
    }
    if (sw == 2) aw = bw = cw = 2;

    if (maydef) o->flags |= SASS_RU_MAYDEF;
    if (allp) {
        /* (a constant for the mask names the predicates that are meant) */
        for (i = 0; i < c->nf; i++)
            if (c->f[i].kind == SASS_K_HEX && c->f[i].r[0][0] == 32) pmask = (unsigned)in->f[i] & 0x7f;
    }
    for (i = 0; allp && i < 7; i++) {
        if (!(pmask >> i & 1)) continue;
        if (allp <= 2) add(o->use, &o->nu, SASS_MAXUSE, allp == 1 ? SASS_RK_P : SASS_RK_UP, (unsigned)i, 1);
        else add(o->def, &o->nd, SASS_MAXDEF + 7, allp == 3 ? SASS_RK_P : SASS_RK_UP, (unsigned)i, 1);
    }
    if (base_is(mn, "CALL")) o->flags |= SASS_RU_CALL;
    if (base_is(mn, "RET")) o->flags |= SASS_RU_RET;
    if (base_is(mn, "EXIT")) o->flags |= SASS_RU_EXIT;

    for (i = 0; i < c->nf; i++) {
        const struct sass_field *f = &c->f[i];
        unsigned pos = f->r[0][0];
        unsigned v = (unsigned)in->f[i];
        cur_pos = (unsigned char)pos;
        switch (f->kind) {
        case SASS_K_REG:
            if (pos == 16) {
                if (data16 == 1) add(o->use, &o->nu, SASS_MAXUSE, SASS_RK_R, v, 4);
                else if (isnodest) add(o->use, &o->nu, SASS_MAXUSE, SASS_RK_R, v, bw);
                else add(o->def, &o->nd, SASS_MAXDEF, SASS_RK_R, v, dw);
            } else if (pos == 64 && data16 == 2) {
                add(o->def, &o->nd, SASS_MAXDEF, SASS_RK_R, v, 4);
            } else {
                int w = addr64(c, i) || i == wide_last ? 2 : pos == 24 ? aw : pos == 32 ? bw : pos == 64 ? cw : ow;
                add(o->use, &o->nu, SASS_MAXUSE, SASS_RK_R, v, w);
            }
            break;
        case SASS_K_UREG:
            if (f->width == 6 && v == 63) break;
            if (pos == 16) add(o->def, &o->nd, SASS_MAXDEF, SASS_RK_UR, v, dw);
            else add(o->use, &o->nu, SASS_MAXUSE, SASS_RK_UR, v, f->width == 6 ? 1 : i == wide_last ? 2 : pos == 24 ? aw : pos == 32 ? bw : pos == 64 ? cw : 1);
            break;
        case SASS_K_PRED:
        case SASS_K_UPRED:
            add(pos == 81 || pos == 84 ? o->def : o->use, pos == 81 || pos == 84 ? &o->nd : &o->nu,
                pos == 81 || pos == 84 ? SASS_MAXDEF : SASS_MAXUSE, f->kind == SASS_K_PRED ? SASS_RK_P : SASS_RK_UP, v, 1);
            break;
        case SASS_K_ENUM: {
            /* an enumeration that spells predicates */
            const struct sass_enum *e = &sass_enums[f->arg];
            const char *s = v < (unsigned)e->n ? e->val[v] : 0, *p;
            if (!s) break;
            if (s[0] == 'R' && s[1] >= '0' && s[1] <= '9' && pos != 16) {
                /* an enumeration that spells a register: the address of SYNCS (mbarrier) as "R19+" in
                   "[R19+URZ]" - without it TRYWAIT read its address 1 cycle after the LEA that made it (nwc's
                   e4m3 tcgen05 conv on the B300: a misaligned address) */
                add(o->use, &o->nu, SASS_MAXUSE, SASS_RK_R, (unsigned)atoi(s + 1), 1);
                break;
            }
            for (p = s; *p; p++) {
                if (p[0] == 'P' && p[1] >= '0' && p[1] <= '6' && (p == s || p[-1] != 'S') &&
                    !(p[2] >= '0' && p[2] <= '9') && !(p[2] >= 'A' && p[2] <= 'Z')) {
                    int up = p > s && p[-1] == 'U';
                    int isdef = (pos == 81 || pos == 84) && f->width == 3;
                    add(isdef ? o->def : o->use, isdef ? &o->nd : &o->nu, isdef ? SASS_MAXDEF : SASS_MAXUSE,
                        up ? SASS_RK_UP : SASS_RK_P, (unsigned)(p[1] - '0'), 1);
                }
            }
            break;
        }
        default:
            break;
        }
    }
}

/* The roles of the instructions seen lately, by what they are (sass_insn_key): the scheduler and the cleanup of
   px_isel ask for those of the same instructions again and again, and each is a sass_print and some parsing. A
   slot holds the last instruction hashed to it. */
#ifndef RC_N
#define RC_N 16384
#endif
static struct rc {
    sass_u64 k[SASS_KEYW];
    int nk;
    struct sass_ru ru;
} *rc;

void sass_roles(const struct sass_insn *in, struct sass_ru *o)
{
    sass_u64 k[SASS_KEYW];
    int nk;
    struct rc *e;
    if (in->cls < 0) {
        roles_of(in, o);
        return;
    }
    if (!rc && !(rc = (struct rc *)calloc(RC_N, sizeof *rc))) {
        roles_of(in, o);
        return;
    }
    nk = sass_insn_key(in, k);
    e = &rc[sass_key_hash(k, nk) & (RC_N - 1)];
    if (e->nk == nk && !memcmp(e->k, k, (size_t)nk * sizeof *k)) {
        *o = e->ru;
        return;
    }
    roles_of(in, o);
    memcpy(e->k, k, (size_t)nk * sizeof *k);
    e->nk = nk;
    e->ru = *o;
}

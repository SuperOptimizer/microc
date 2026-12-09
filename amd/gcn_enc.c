/* gcn_enc.c - AMD GPU instructions into machine code, and as assembler text (gcn.h). The layouts are those of
   AMD's ISA manuals: "RDNA2 Instruction Set Architecture" (gfx10.3) chapter 13, "RDNA3" (gfx11), "RDNA4" (gfx12),
   "CDNA3" (gfx942). */
#include "gcn.h"
#include <stdio.h>
#include <string.h>

#define G(fmt, name, a, b, c, d, na, nb, nc, nd) {GF_##fmt, {a, b, c, d}, {na, nb, nc, nd}},
const struct gcn_opinfo gcn_ops[G_COUNT] = {{0, {-1, -1, -1, -1}, {0, 0, 0, 0}},
#include "gcn_optab.h"
};
#undef G

int gcn_target_of(unsigned gfxv, struct gcn_target *t)
{
    static char name[16];
    memset(t, 0, sizeof *t);
    t->gfxv = gfxv;
    snprintf(name, sizeof name, "gfx%u%u%x", gfxv / 10000, gfxv / 100 % 100, gfxv % 100);
    t->name = name;
    t->maxsgpr = 106;
    t->maxvgpr = 256;
    t->vfile = 1024, t->simds = 2, t->vgran = 16; /* (RDNA, wave32, CU mode: a workgroup on one CU's two SIMDs) */
    if (gfxv >= 100100 && gfxv < 110000)
        t->fam = GFX10, t->wave = 32;
    else if (gfxv >= 110000 && gfxv < 120000)
        t->fam = GFX11, t->wave = 32;
    else if (gfxv >= 120000 && gfxv < 130000)
        t->fam = GFX12, t->wave = 32;
    else if (gfxv >= 90400 && gfxv < 90500)
        t->fam = GFX942, t->wave = 64, t->maxsgpr = 102, t->maxvgpr = 512, t->vfile = 512, t->simds = 4, t->vgran = 8;
    else
        return 0;
    return 1;
}
int gcn_vbudget(const struct gcn_target *t, unsigned n)
{
    int waves = (int)((n ? n : 1) + (unsigned)t->wave - 1) / t->wave, per = (waves + t->simds - 1) / t->simds;
    int b = t->vfile / per / t->vgran * t->vgran;
    return b > t->maxvgpr ? t->maxvgpr : b;
}

static int has_lit(const struct gmi *m)
{
    int i;
    for (i = 0; i < m->ns; i++)
        if (m->s[i] == GR_LIT)
            return 1;
    return 0;
}

static int src9(int r) { return r < 0 ? 0 : r & 511; }

/* the short form of a VOP1/VOP2/VOPC instruction will do */
static int short_ok(const struct gmi *m, int fmt)
{
    if (m->e64 || m->neg || m->abs || m->clamp || m->omod || m->opsel)
        return 0;
    if (fmt == GF_VOP1)
        return 1;
    if (m->ns >= 2 && !GR_ISV(m->s[1]))
        return 0;
    if (fmt == GF_VOPC)
        return m->d[0] == GR_VCC;
    if (m->op == G_V_CNDMASK_B32)
        return m->s[2] == GR_VCC;
    if (m->op == G_V_ADD_CO_CI_U32 || m->op == G_V_SUB_CO_CI_U32 || m->op == G_V_SUBREV_CO_CI_U32)
        return m->d[1] == GR_VCC && m->s[2] == GR_VCC;
    return 1;
}

int gcn_encode(const struct gcn_target *t, const struct gmi *m, unsigned *w)
{
    const struct gcn_opinfo *o = &gcn_ops[m->op];
    int op = o->op[t->fam], n = 1, fmt = o->fmt;
    unsigned d0 = m->nd ? (unsigned)m->d[0] & 511 : 0;
    if (m->op == G_LABEL)
        return 0;
    if (op < 0 && op != -2)
        return -1;
    if (t->fam != GFX10 && t->fam != GFX11)
        return -1; /* (gfx12 and gfx942: their layouts come with stage 2) */
    switch (fmt) {
    case GF_SOP2:
        w[0] = 0x80000000u | (unsigned)op << 23 | d0 << 16 | (unsigned)src9(m->s[1]) << 8 | (unsigned)src9(m->s[0]);
        break;
    case GF_SOPK:
        w[0] = 0xB0000000u | (unsigned)op << 23 | (m->nd ? d0 : m->ns ? (unsigned)src9(m->s[0]) : (unsigned)GR_NULL) << 16 | ((unsigned)m->imm & 0xffff);
        break;
    case GF_SOP1:
        w[0] = 0xBE800000u | (m->nd ? d0 : 0) << 16 | (unsigned)op << 8 | (m->ns ? (unsigned)src9(m->s[0]) : 0);
        break;
    case GF_SOPC:
        w[0] = 0xBF000000u | (unsigned)op << 16 | (unsigned)src9(m->s[1]) << 8 | (unsigned)src9(m->s[0]);
        break;
    case GF_SOPP:
        w[0] = 0xBF800000u | (unsigned)op << 16 | ((unsigned)m->imm & 0xffff);
        break;
    case GF_SMEM:
        w[0] = 0xF4000000u | (unsigned)op << 18 | (unsigned)m->glc << 16 | (unsigned)m->dlc << 14 | (m->nd ? d0 : 0) << 6 |
               (m->ns ? (unsigned)m->s[0] >> 1 : 0);
        w[1] = m->ns ? (unsigned)GR_NULL << 25 | ((unsigned)m->imm & 0x1fffff) : 0;
        n = 2;
        break;
    case GF_VOP1:
    case GF_VOP2:
    case GF_VOPC:
        if (op >= 0 && short_ok(m, fmt)) {
            if (fmt == GF_VOP1)
                w[0] = 0x7E000000u | (m->nd ? d0 & 255 : 0) << 17 | (unsigned)op << 9 | (m->ns ? (unsigned)src9(m->s[0]) : 0);
            else if (fmt == GF_VOP2)
                w[0] = (unsigned)op << 25 | (d0 & 255) << 17 | ((unsigned)src9(m->s[1]) & 255) << 9 | (unsigned)src9(m->s[0]);
            else
                w[0] = 0x7C000000u | (unsigned)op << 17 | ((unsigned)src9(m->s[1]) & 255) << 9 | (unsigned)src9(m->s[0]);
            break;
        }
        /* as VOP3 */
        if (op < 0)
            return -1;
        op = fmt == GF_VOPC ? op : fmt == GF_VOP2 ? 0x100 + op : 0x180 + op;
        if (m->op == G_V_ADD_CO_CI_U32 || m->op == G_V_SUB_CO_CI_U32 || m->op == G_V_SUBREV_CO_CI_U32) {
            w[0] = 0xD4000000u | (unsigned)op << 16 | (unsigned)m->clamp << 15 | ((unsigned)m->d[1] & 127) << 8 | (d0 & 255);
            w[1] = (unsigned)src9(m->s[2]) << 18 | (unsigned)src9(m->s[1]) << 9 | (unsigned)src9(m->s[0]);
            n = 2;
            break;
        }
        goto vop3;
    case GF_VOP3:
    vop3:
        w[0] = 0xD4000000u | (unsigned)op << 16 | (unsigned)m->clamp << 15 | (unsigned)(m->opsel & 15) << 11 | (unsigned)(m->abs & 7) << 8 | (d0 & 255);
        w[1] = (unsigned)(m->neg & 7) << 29 | (unsigned)(m->omod & 3) << 27 | (m->ns > 2 ? (unsigned)src9(m->s[2]) : 0) << 18 |
               (m->ns > 1 ? (unsigned)src9(m->s[1]) : 0) << 9 | (m->ns ? (unsigned)src9(m->s[0]) : 0);
        n = 2;
        break;
    case GF_VOP3B:
        w[0] = 0xD4000000u | (unsigned)op << 16 | (unsigned)m->clamp << 15 | ((unsigned)m->d[1] & 127) << 8 | (d0 & 255);
        w[1] = (unsigned)(m->neg & 7) << 29 | (unsigned)(m->omod & 3) << 27 | (m->ns > 2 ? (unsigned)src9(m->s[2]) : 0) << 18 |
               (m->ns > 1 ? (unsigned)src9(m->s[1]) : 0) << 9 | (unsigned)src9(m->s[0]);
        n = 2;
        break;
    case GF_VOP3P:
        w[0] = 0xCC000000u | (unsigned)op << 16 | (unsigned)m->clamp << 15 | (unsigned)(m->opsel_hi >> 2 & 1) << 14 |
               (unsigned)(m->opsel & 7) << 11 | (unsigned)(m->neg_hi & 7) << 8 | (d0 & 255);
        w[1] = (unsigned)(m->neg & 7) << 29 | (unsigned)(m->opsel_hi & 3) << 27 | (m->ns > 2 ? (unsigned)src9(m->s[2]) : 0) << 18 |
               (m->ns > 1 ? (unsigned)src9(m->s[1]) : 0) << 9 | (unsigned)src9(m->s[0]);
        n = 2;
        break;
    case GF_DS: {
        unsigned off0 = (unsigned)m->imm & 255, off1 = m->off1;
        if (m->op != G_DS_READ2_B32 && m->op != G_DS_READ2_B64 && m->op != G_DS_WRITE2_B32 && m->op != G_DS_WRITE2_B64)
            off1 = (unsigned)m->imm >> 8 & 255;
        w[0] = 0xD8000000u | (unsigned)op << 18 | off1 << 8 | off0;
        w[1] = (m->nd ? d0 & 255 : 0) << 24 | (m->ns > 2 ? (unsigned)m->s[2] & 255 : 0) << 16 | (m->ns > 1 ? (unsigned)m->s[1] & 255 : 0) << 8 |
               ((unsigned)m->s[0] & 255);
        n = 2;
        break;
    }
    case GF_GLOBAL:
        if (t->fam == GFX11)
            w[0] = 0xDC000000u | (unsigned)op << 18 | (unsigned)m->dlc << 13 | (unsigned)m->slc << 15 | (unsigned)m->glc << 14 | 2u << 16 |
                   ((unsigned)m->imm & 0x1fff);
        else
            w[0] = 0xDC000000u | (unsigned)op << 18 | (unsigned)m->slc << 17 | (unsigned)m->glc << 16 | 2u << 14 | (unsigned)m->dlc << 12 |
                   ((unsigned)m->imm & 0xfff);
        w[1] = (m->nd ? d0 & 255 : 0) << 24 | (m->saddr ? (unsigned)m->s[2] & 127 : (unsigned)(t->fam == GFX11 ? 124 : GR_NULL)) << 16 |
               (m->ns > 1 && m->s[1] >= 0 ? (unsigned)m->s[1] & 255 : 0) << 8 | ((unsigned)m->s[0] & 255);
        n = 2;
        break;
    case GF_FLAT: /* (the GLOBAL encoding, segment 0, no scalar base; no offset: gfx10's flat offsets are not used) */
        if (t->fam == GFX11)
            w[0] = 0xDC000000u | (unsigned)op << 18 | (unsigned)m->dlc << 13 | (unsigned)m->slc << 15 | (unsigned)m->glc << 14;
        else
            w[0] = 0xDC000000u | (unsigned)op << 18 | (unsigned)m->slc << 17 | (unsigned)m->glc << 16 | (unsigned)m->dlc << 12;
        w[1] = (m->nd ? d0 & 255 : 0) << 24 | (unsigned)(t->fam == GFX11 ? 124 : GR_NULL) << 16 |
               (m->ns > 1 && m->s[1] >= 0 ? (unsigned)m->s[1] & 255 : 0) << 8 | ((unsigned)m->s[0] & 255);
        n = 2;
        break;
    case GF_MUBUF: /* (only the cache invalidations, which have no operands) */
        w[0] = 0xE0000000u | (unsigned)op << 18;
        w[1] = 0;
        n = 2;
        break;
    default:
        return -1;
    }
    if (has_lit(m))
        w[n++] = m->lit;
    return n;
}

/* ---- text ---- */

static int preg(char *b, int r, int wd, unsigned lit)
{
    if (r >= 256 && r < 512)
        return wd > 1 ? sprintf(b, "v[%d:%d]", r - 256, r - 256 + wd - 1) : sprintf(b, "v%d", r - 256);
    if (r >= 0 && r <= 105)
        return wd > 1 ? sprintf(b, "s[%d:%d]", r, r + wd - 1) : sprintf(b, "s%d", r);
    if (GR_ISVV(r))
        return sprintf(b, "%%v%d.%d%s", (r - GR_VV(0)) / 4, (r - GR_VV(0)) % 4, wd > 1 ? "w" : "");
    if (GR_ISVS(r))
        return sprintf(b, "%%s%d.%d%s", (r - GR_VS(0)) / 4, (r - GR_VS(0)) % 4, wd > 1 ? "w" : "");
    switch (r) {
    case GR_VCC: return sprintf(b, wd > 1 ? "vcc" : "vcc_lo");
    case GR_VCC_HI: return sprintf(b, "vcc_hi");
    case GR_M0: return sprintf(b, "m0");
    case GR_NULL: return sprintf(b, "null");
    case GR_EXEC: return sprintf(b, wd > 1 ? "exec" : "exec_lo");
    case GR_EXEC_HI: return sprintf(b, "exec_hi");
    case GR_SCC: return sprintf(b, "scc");
    case GR_LIT: return sprintf(b, "0x%x", lit);
    case GR_F05: return sprintf(b, "0.5");
    case GR_FM05: return sprintf(b, "-0.5");
    case GR_F1: return sprintf(b, "1.0");
    case GR_FM1: return sprintf(b, "-1.0");
    case GR_F2: return sprintf(b, "2.0");
    case GR_FM2: return sprintf(b, "-2.0");
    case GR_F4: return sprintf(b, "4.0");
    case GR_FM4: return sprintf(b, "-4.0");
    }
    if (r >= 128 && r <= 192)
        return sprintf(b, "%d", r - 128);
    if (r >= 193 && r <= 208)
        return sprintf(b, "%d", 192 - r);
    return sprintf(b, "?%d", r);
}

int gcn_print(const struct gcn_target *t, const struct gmi *m, char *buf, int cap)
{
    const struct gcn_opinfo *o = &gcn_ops[m->op];
    char b[512];
    int k = 0, i, fmt = o->fmt;
    const char *name = o->name[t->fam];
    if (m->op == G_LABEL)
        return snprintf(buf, (size_t)cap, "L%d:", m->imm);
    if (!name || !name[0])
        name = o->name[0];
    k += sprintf(b + k, "%s", name);
    if ((fmt == GF_VOP1 || fmt == GF_VOP2 || fmt == GF_VOPC) && !short_ok(m, fmt))
        k += sprintf(b + k, "_e64");
    k += sprintf(b + k, " ");
    switch (fmt) {
    case GF_SOPP:
        if (m->op == G_S_WAITCNT) {
            int vm = (m->imm & 15) | (m->imm >> 14 & 3) << 4, lgkm = m->imm >> 8 & 63, ex = m->imm >> 4 & 7;
            k += sprintf(b + k, "vmcnt(%d) expcnt(%d) lgkmcnt(%d)", vm, ex, lgkm);
        } else if (m->op == G_S_ENDPGM || m->op == G_S_BARRIER || m->op == G_S_CODE_END)
            ;
        else
            k += sprintf(b + k, "%d", (short)m->imm);
        break;
    case GF_SOPK:
        if (m->nd)
            k += preg(b + k, m->d[0], m->dw[0], 0);
        else
            k += sprintf(b + k, "null");
        k += sprintf(b + k, ", 0x%x", m->imm & 0xffff);
        break;
    case GF_SMEM:
        if (m->nd) {
            k += preg(b + k, m->d[0], m->dw[0], 0);
            if (m->ns)
                k += sprintf(b + k, ", "), k += preg(b + k, m->s[0], 2, 0), k += sprintf(b + k, ", 0x%x", m->imm);
        }
        if (m->glc)
            k += sprintf(b + k, " glc");
        if (m->dlc)
            k += sprintf(b + k, " dlc");
        break;
    case GF_DS:
        if (m->nd)
            k += preg(b + k, m->d[0], m->dw[0], 0), k += sprintf(b + k, ", ");
        for (i = 0; i < m->ns; i++) {
            if (i)
                k += sprintf(b + k, ", ");
            k += preg(b + k, m->s[i], m->sw[i], 0);
        }
        if (m->op == G_DS_READ2_B32 || m->op == G_DS_READ2_B64 || m->op == G_DS_WRITE2_B32 || m->op == G_DS_WRITE2_B64)
            k += sprintf(b + k, " offset0:%d offset1:%d", m->imm & 255, m->off1);
        else if (m->imm)
            k += sprintf(b + k, " offset:%d", m->imm & 0xffff);
        break;
    case GF_GLOBAL:
        if (m->nd)
            k += preg(b + k, m->d[0], m->dw[0], 0), k += sprintf(b + k, ", ");
        k += preg(b + k, m->s[0], m->saddr ? 1 : 2, 0);
        if (m->ns > 1 && m->s[1] >= 0)
            k += sprintf(b + k, ", "), k += preg(b + k, m->s[1], m->sw[1], 0);
        k += sprintf(b + k, ", ");
        if (m->saddr)
            k += preg(b + k, m->s[2], 2, 0);
        else
            k += sprintf(b + k, "off");
        if (m->imm)
            k += sprintf(b + k, " offset:%d", ((m->imm & 0xfff) ^ 0x800) - 0x800);
        if (m->glc)
            k += sprintf(b + k, " glc");
        if (m->slc)
            k += sprintf(b + k, " slc");
        if (m->dlc)
            k += sprintf(b + k, " dlc");
        break;
    default:
        for (i = 0; i < m->nd; i++) {
            if (i)
                k += sprintf(b + k, ", ");
            k += preg(b + k, m->d[i], m->dw[i], m->lit);
        }
        for (i = 0; i < m->ns; i++) {
            if (m->nd || i)
                k += sprintf(b + k, ", ");
            if (m->neg >> i & 1)
                k += sprintf(b + k, "-");
            if (m->abs >> i & 1)
                k += sprintf(b + k, "|");
            k += preg(b + k, m->s[i], m->sw[i], m->lit);
            if (m->abs >> i & 1)
                k += sprintf(b + k, "|");
        }
        if (fmt == GF_VOP3P) {
            if (m->opsel)
                k += sprintf(b + k, " op_sel:[%d,%d,%d]", m->opsel & 1, m->opsel >> 1 & 1, m->opsel >> 2 & 1);
            if (m->opsel_hi != 7 && m->op != G_V_FMA_MIX_F32 && m->op != G_V_FMA_MIXLO_F16 && m->op != G_V_FMA_MIXHI_F16)
                k += sprintf(b + k, " op_sel_hi:[%d,%d,%d]", m->opsel_hi & 1, m->opsel_hi >> 1 & 1, m->opsel_hi >> 2 & 1);
            else if (m->opsel_hi && (m->op == G_V_FMA_MIX_F32 || m->op == G_V_FMA_MIXLO_F16 || m->op == G_V_FMA_MIXHI_F16))
                k += sprintf(b + k, " op_sel_hi:[%d,%d,%d]", m->opsel_hi & 1, m->opsel_hi >> 1 & 1, m->opsel_hi >> 2 & 1);
        } else if (m->opsel)
            k += sprintf(b + k, " op_sel:[%d,%d,%d,%d]", m->opsel & 1, m->opsel >> 1 & 1, m->opsel >> 2 & 1, m->opsel >> 3 & 1);
        if (m->clamp)
            k += sprintf(b + k, " clamp");
        if (m->omod)
            k += sprintf(b + k, " %s", m->omod == 1 ? "mul:2" : m->omod == 2 ? "mul:4" : "div:2");
    }
    while (k > 0 && b[k - 1] == ' ')
        b[--k] = 0;
    return snprintf(buf, (size_t)cap, "%s", b);
}

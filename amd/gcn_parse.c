/* gcn_parse.c - AMD GPU assembler text (LLVM's syntax, the subset gcn_print writes and hand-written kernels and
   inline asm use) into instructions (gcn.h). */
#include "gcn.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int lookup(const struct gcn_target *t, const char *name, int *e64)
{
    char nm[64];
    size_t k = strlen(name);
    int i, f;
    *e64 = 0;
    if (k >= sizeof nm)
        return -1;
    memcpy(nm, name, k + 1);
    if (k > 4 && (!strcmp(nm + k - 4, "_e64") || !strcmp(nm + k - 4, "_e32"))) {
        *e64 = nm[k - 2] == '6';
        nm[k - 4] = 0;
    }
    for (f = t->fam;; f = 0) {
        for (i = 1; i < G_LABEL; i++)
            if (gcn_ops[i].name[f] && !strcmp(gcn_ops[i].name[f], nm))
                return i;
        if (f == 0)
            break;
    }
    return -1;
}

static const char *skipws(const char *p)
{
    while (*p == ' ' || *p == '\t')
        p++;
    return p;
}

/* one operand: register code, width, literal; returns 0 if not understood */
static int operand(const char *s, int *r, int *wd, unsigned *lit, int *neg, int *abs)
{
    char *e;
    long v;
    int a, b;
    *wd = 1;
    *neg = *abs = 0;
    s = skipws(s);
    if (*s == '-' && !isdigit((unsigned char)s[1])) {
        *neg = 1;
        s++;
    }
    if (*s == '|') {
        *abs = 1;
        s++;
    }
    /* virtual registers (the lowering's): %vN, %vN.k (its k-th dword), %vN:w (w dwords), %vN.k:w; %sN likewise */
    if (s[0] == '%' && (s[1] == 'v' || s[1] == 's') && isdigit((unsigned char)s[2])) {
        long id = strtol(s + 2, &e, 10);
        int part = 0;
        if (*e == '.')
            part = (int)strtol(e + 1, &e, 10);
        if (*e == ':')
            *wd = (int)strtol(e + 1, &e, 10);
        *r = (s[1] == 'v' ? GR_VV(0) : GR_VS(0)) + (int)(id * 4 + part);
        return 1;
    }
    if (sscanf(s, "v[%d:%d]", &a, &b) == 2) {
        *r = GR_V(a), *wd = b - a + 1;
        return 1;
    }
    if (sscanf(s, "s[%d:%d]", &a, &b) == 2) {
        *r = GR_S(a), *wd = b - a + 1;
        return 1;
    }
    if ((s[0] == 'v' || s[0] == 's') && isdigit((unsigned char)s[1])) {
        *r = (s[0] == 'v' ? 256 : 0) + atoi(s + 1);
        return 1;
    }
    if (!strncmp(s, "vcc_lo", 6)) return *r = GR_VCC, 1;
    if (!strncmp(s, "vcc_hi", 6)) return *r = GR_VCC_HI, 1;
    if (!strncmp(s, "vcc", 3)) return *r = GR_VCC, *wd = 2, 1;
    if (!strncmp(s, "exec_lo", 7)) return *r = GR_EXEC, 1;
    if (!strncmp(s, "exec_hi", 7)) return *r = GR_EXEC_HI, 1;
    if (!strncmp(s, "exec", 4)) return *r = GR_EXEC, *wd = 2, 1;
    if (!strncmp(s, "m0", 2)) return *r = GR_M0, 1;
    if (!strncmp(s, "null", 4)) return *r = GR_NULL, 1;
    if (!strncmp(s, "scc", 3)) return *r = GR_SCC, 1;
    if (!strncmp(s, "src_shared_base", 15)) return *r = 235, 1;
    if (!strncmp(s, "src_private_base", 16)) return *r = 237, 1;
    if (!strncmp(s, "0.5", 3)) return *r = GR_F05, 1;
    if (!strncmp(s, "-0.5", 4)) return *r = GR_FM05, 1;
    if (!strncmp(s, "1.0", 3)) return *r = GR_F1, 1;
    if (!strncmp(s, "-1.0", 4)) return *r = GR_FM1, 1;
    if (!strncmp(s, "2.0", 3)) return *r = GR_F2, 1;
    if (!strncmp(s, "-2.0", 4)) return *r = GR_FM2, 1;
    if (!strncmp(s, "4.0", 3)) return *r = GR_F4, 1;
    if (!strncmp(s, "-4.0", 4)) return *r = GR_FM4, 1;
    v = strtol(s, &e, 0);
    if (e != s) {
        if (v >= -16 && v <= 64)
            *r = GR_INT((int)v);
        else
            *r = GR_LIT, *lit = (unsigned)v;
        return 1;
    }
    return 0;
}

/* splits the operand text at commas outside brackets and parentheses */
static int split(char *s, char **f, int max)
{
    int n = 0, depth = 0;
    char *p = s;
    if (!*skipws(s))
        return 0;
    f[n++] = s;
    for (; *p; p++) {
        if (*p == '[' || *p == '(')
            depth++;
        else if (*p == ']' || *p == ')')
            depth--;
        else if (*p == ',' && !depth && n < max) {
            *p = 0;
            f[n++] = p + 1;
        }
    }
    return n;
}

static int has_dst_ds(int op)
{
    const char *n = gcn_ops[op].name[0];
    return strstr(n, "read") || strstr(n, "rtn") || strstr(n, "permute") || strstr(n, "swizzle");
}

/* Parses one instruction. labels: called for a branch's target name, gives its number. 0 on success, else *err. */
int gcn_parse(const struct gcn_target *t, const char *line, struct gmi *m, int (*label)(void *, const char *), void *ctx, const char **err)
{
    char buf[512], *p, *ops, *f[12], mn[64];
    int n, i, op, e64, fmt, ndst, r, wd, neg, abs;
    unsigned lit = 0;
    static char ebuf[600];
    memset(m, 0, sizeof *m);
    m->d[0] = m->d[1] = GR_NONE;
    for (i = 0; i < 4; i++)
        m->s[i] = GR_NONE;
    snprintf(buf, sizeof buf, "%s", line);
    if ((p = strstr(buf, "//")) != 0 || (p = strchr(buf, ';')) != 0)
        *p = 0;
    p = (char *)skipws(buf);
    for (i = 0; p[i] && !isspace((unsigned char)p[i]) && i < 63; i++)
        mn[i] = p[i];
    mn[i] = 0;
    ops = p + i;
    op = lookup(t, mn, &e64);
    if (op < 0) {
        snprintf(ebuf, sizeof ebuf, "unknown instruction %s", mn);
        *err = ebuf;
        return -1;
    }
    m->op = (unsigned short)op;
    m->e64 = (unsigned char)e64;
    fmt = gcn_ops[op].fmt;
    if (fmt == GF_VOP3P)
        m->opsel_hi = (op == G_V_FMA_MIX_F32 || op == G_V_FMA_MIXLO_F16 || op == G_V_FMA_MIXHI_F16) ? 0 : 7;
    /* the trailing modifiers: words after the last operand (glc, off, offset:N, op_sel:[..] ...) */
    if (op == G_S_WAITCNT) {
        int vm = 63, ex = 7, lg = 63;
        const char *s = skipws(ops), *a;
        if ((a = strstr(s, "vmcnt(")) != 0)
            vm = atoi(a + 6);
        if ((a = strstr(s, "expcnt(")) != 0)
            ex = atoi(a + 7);
        if ((a = strstr(s, "lgkmcnt(")) != 0)
            lg = atoi(a + 8);
        if (!strchr(s, '('))
            m->imm = (int)strtol(s, 0, 0);
        else
            m->imm = (vm & 15) | (vm >> 4 & 3) << 14 | (ex & 7) << 4 | (lg & 63) << 8;
        return 0;
    }
    n = split(ops, f, 12);
    if (n) {
        /* modifiers are separated by spaces in the last field */
        char *last = f[n - 1], *q, *tok;
        char *save;
        q = (char *)skipws(last);
        /* the operand itself is the first token of the last field (unless it is a modifier) */
        tok = strtok_r(q, " \t", &save);
        f[n - 1] = tok ? tok : q;
        for (tok = strtok_r(0, " \t", &save); tok; tok = strtok_r(0, " \t", &save)) {
            if (!strcmp(tok, "glc") || !strcmp(tok, "sc0"))
                m->glc = 1;
            else if (!strcmp(tok, "slc"))
                m->slc = 1;
            else if (!strcmp(tok, "dlc"))
                m->dlc = 1;
            else if (!strcmp(tok, "clamp"))
                m->clamp = 1;
            else if (!strncmp(tok, "offset:", 7)) {
                if (!strncmp(tok + 7, "swizzle(SWAP,", 13))
                    m->imm = 0x401f | (atoi(tok + 20) << 10);
                else
                    m->imm = (int)strtol(tok + 7, 0, 0);
            } else if (!strncmp(tok, "offset0:", 8))
                m->imm = (int)strtol(tok + 8, 0, 0);
            else if (!strncmp(tok, "offset1:", 8))
                m->off1 = (unsigned char)strtol(tok + 8, 0, 0);
            else if (!strncmp(tok, "op_sel:[", 8) || !strncmp(tok, "op_sel_hi:[", 11) || !strncmp(tok, "neg_lo:[", 8) || !strncmp(tok, "neg_hi:[", 8)) {
                int bits = 0, k = 0;
                char *c = strchr(tok, '[') + 1;
                for (; *c && *c != ']'; c++)
                    if (*c == '0' || *c == '1')
                        bits |= (*c - '0') << k++;
                if (tok[3] == 's' && tok[6] == ':')
                    m->opsel = (unsigned char)bits;
                else if (tok[3] == 's')
                    m->opsel_hi = (unsigned char)bits;
                else if (tok[4] == 'l')
                    m->neg = (unsigned char)bits;
                else
                    m->neg_hi = (unsigned char)bits;
            } else if (!strcmp(tok, "mul:2"))
                m->omod = 1;
            else if (!strcmp(tok, "mul:4"))
                m->omod = 2;
            else if (!strcmp(tok, "div:2"))
                m->omod = 3;
            else if (!strcmp(tok, "off") && (fmt == GF_GLOBAL || fmt == GF_FLAT))
                ; /* (the base address is the VGPR pair) */
            else {
                snprintf(ebuf, sizeof ebuf, "%s: modifier %s", mn, tok);
                *err = ebuf;
                return -1;
            }
        }
    }
    /* the operands, by format */
    if (fmt == GF_SOPP) {
        if (n) {
            char *e;
            long v = strtol(skipws(f[0]), &e, 0);
            if (e == skipws(f[0])) {
                if (!label) {
                    *err = "a label where none can be";
                    return -1;
                }
                m->imm = label(ctx, skipws(f[0]));
                m->lit = 1; /* (imm is a label) */
            } else
                m->imm = (int)v;
        }
        return 0;
    }
    if (fmt == GF_SOPK) {
        if (op == G_S_SETREG_B32) {
            m->imm = (int)strtol(skipws(f[0]), 0, 0);
            operand(f[1], &r, &wd, &lit, &neg, &abs);
            m->nd = 1, m->d[0] = r, m->dw[0] = 1;
        } else {
            operand(f[0], &r, &wd, &lit, &neg, &abs);
            m->nd = 1, m->d[0] = r, m->dw[0] = 1;
            m->imm = (int)strtol(skipws(f[1]), 0, 0);
        }
        return 0;
    }
    if (fmt == GF_SMEM) {
        if (n) {
            operand(f[0], &r, &wd, &lit, &neg, &abs);
            m->nd = 1, m->d[0] = r, m->dw[0] = (unsigned char)wd;
        }
        if (n > 1) {
            operand(f[1], &r, &wd, &lit, &neg, &abs);
            m->ns = 1, m->s[0] = r, m->sw[0] = 2;
            m->imm = (int)strtol(skipws(f[2]), 0, 0);
        }
        return 0;
    }
    if (fmt == GF_MUBUF)
        return 0;
    if (fmt == GF_GLOBAL || fmt == GF_FLAT) {
        int k = 0, isstore = strstr(gcn_ops[op].name[0], "store") != 0, isatom = strstr(gcn_ops[op].name[0], "atomic") != 0;
        if (!isstore && (!isatom || m->glc)) {
            operand(f[k++], &r, &wd, &lit, &neg, &abs);
            m->nd = 1, m->d[0] = r, m->dw[0] = (unsigned char)wd;
        }
        operand(f[k++], &r, &wd, &lit, &neg, &abs);
        m->s[0] = r, m->sw[0] = (unsigned char)wd;
        m->ns = 1;
        if (isstore || isatom) {
            operand(f[k++], &r, &wd, &lit, &neg, &abs);
            m->s[1] = r, m->sw[1] = (unsigned char)wd;
        }
        m->ns = 3;
        if (fmt == GF_GLOBAL && k < n && strcmp(skipws(f[k]), "off")) {
            operand(f[k], &r, &wd, &lit, &neg, &abs);
            m->s[2] = r, m->sw[2] = 2, m->saddr = 1;
        }
        return 0;
    }
    if (fmt == GF_DS) {
        int k = 0;
        if (has_dst_ds(op)) {
            operand(f[k++], &r, &wd, &lit, &neg, &abs);
            m->nd = 1, m->d[0] = r, m->dw[0] = (unsigned char)wd;
        }
        for (; k < n; k++) {
            operand(f[k], &r, &wd, &lit, &neg, &abs);
            m->s[m->ns] = r, m->sw[m->ns++] = (unsigned char)wd;
        }
        return 0;
    }
    /* scalar and vector ALU */
    ndst = 1;
    if (fmt == GF_SOPC || op == G_S_SETPC_B64)
        ndst = 0;
    if (op == G_V_NOP)
        ndst = 0;
    if (fmt == GF_VOP3B || op == G_V_ADD_CO_CI_U32 || op == G_V_SUB_CO_CI_U32 || op == G_V_SUBREV_CO_CI_U32)
        ndst = 2;
    for (i = 0; i < n; i++) {
        if (!operand(f[i], &r, &wd, &lit, &neg, &abs)) {
            snprintf(ebuf, sizeof ebuf, "%s: operand %s", mn, f[i]);
            *err = ebuf;
            return -1;
        }
        if (r == GR_LIT)
            m->lit = lit;
        if (i < ndst)
            m->d[m->nd] = r, m->dw[m->nd++] = (unsigned char)wd;
        else {
            if (neg)
                m->neg |= (unsigned char)(1 << m->ns);
            if (abs)
                m->abs |= (unsigned char)(1 << m->ns);
            m->s[m->ns] = r, m->sw[m->ns++] = (unsigned char)wd;
        }
    }
    return 0;
}

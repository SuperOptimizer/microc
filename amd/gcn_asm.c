/* gcn_asm.c - instructions with labels into code (gcn.h).

   A branch reaches 32767 dwords either way; one to farther (a big kernel) becomes s_getpc_b64 s[44:45], the offset
   added (s_add_u32 / s_addc_u32: SCC is lost), s_setpc_b64, a conditional one behind the opposite branch over it.
   s[44:45] (GCN_SFAR) are the assembler's. */
#include "gcn.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int is_branch(int op)
{
    return op == G_S_BRANCH || op == G_S_CBRANCH_SCC0 || op == G_S_CBRANCH_SCC1 || op == G_S_CBRANCH_VCCZ || op == G_S_CBRANCH_VCCNZ ||
           op == G_S_CBRANCH_EXECZ || op == G_S_CBRANCH_EXECNZ;
}
static int opposite(int op)
{
    switch (op) {
    case G_S_CBRANCH_SCC0: return G_S_CBRANCH_SCC1;
    case G_S_CBRANCH_SCC1: return G_S_CBRANCH_SCC0;
    case G_S_CBRANCH_VCCZ: return G_S_CBRANCH_VCCNZ;
    case G_S_CBRANCH_VCCNZ: return G_S_CBRANCH_VCCZ;
    case G_S_CBRANCH_EXECZ: return G_S_CBRANCH_EXECNZ;
    case G_S_CBRANCH_EXECNZ: return G_S_CBRANCH_EXECZ;
    }
    return -1;
}
/* the dwords of a far branch */
static int farsize(int op) { return op == G_S_BRANCH ? 5 : 6; }

static int put(const struct gcn_target *t, const char *line, unsigned *out)
{
    struct gmi m;
    const char *err = 0;
    if (gcn_parse(t, line, &m, 0, 0, &err))
        return -1;
    return gcn_encode(t, &m, out);
}

int gcn_assemble(const struct gcn_target *t, const struct gmi *mi, int n, unsigned char **code, int *size)
{
    int i, nl = 0, pos = 0, k, ka, changed;
    int *at, *lab;
    unsigned char *far;
    unsigned w[8], *out;
    struct gmi tmp;
    for (i = 0; i < n; i++)
        if (mi[i].op == G_LABEL && mi[i].imm + 1 > nl)
            nl = mi[i].imm + 1;
    at = (int *)malloc(sizeof(int) * (size_t)(n + 1));
    lab = (int *)calloc((size_t)nl + 1, sizeof(int));
    far = (unsigned char *)calloc((size_t)n + 1, 1);
    do {
        pos = 0;
        for (i = 0; i < n; i++) {
            at[i] = pos;
            if (mi[i].op == G_LABEL) {
                lab[mi[i].imm] = pos;
                continue;
            }
            if (far[i]) {
                pos += farsize(mi[i].op);
                continue;
            }
            k = gcn_encode(t, &mi[i], w);
            if (k < 0) {
                free(at), free(lab), free(far);
                return -1 - i;
            }
            pos += k;
        }
        changed = 0;
        for (i = 0; i < n; i++)
            if (is_branch(mi[i].op) && !far[i]) {
                int off = lab[mi[i].imm] - (at[i] + 1);
                if (off < -32768 || off > 32767 || getenv("PG_FARALL"))
                    far[i] = 1, changed = 1;
            }
    } while (changed);
    /* padding the GPU's instruction prefetch may read past the end: s_code_end (RDNA), 64 bytes and more */
    k = pos + 16;
    k = (k + 15) & ~15;
    out = (unsigned *)calloc((size_t)k, 4);
    for (i = 0; i < n; i++) {
        if (mi[i].op == G_LABEL)
            continue;
        tmp = mi[i];
        if (far[i]) {
            int p = at[i];
            long long delta;
            char b[64];
            if (tmp.op != G_S_BRANCH) {
                tmp.op = (unsigned short)opposite(tmp.op);
                tmp.imm = 5;
                gcn_encode(t, &tmp, out + p++);
            }
            delta = 4ll * lab[mi[i].imm] - 4ll * (p + 1); /* (from the instruction after s_getpc) */
            snprintf(b, sizeof b, "s_add_u32 s%d, s%d, 0x%x", GCN_SFAR, GCN_SFAR, (unsigned)delta);
            ka = put(t, b, out + p + 1); /* (a small offset, an inline constant: one dword, then s_nop) */
            if (ka == 1)
                out[p + 2] = 0xBF800000u;
            if (put(t, "s_getpc_b64 s[44:45]", out + p) != 1 || ka < 1 || ka > 2) {
                free(at), free(lab), free(far), free(out);
                return -1 - i;
            }
            snprintf(b, sizeof b, "s_addc_u32 s%d, s%d, %d", GCN_SFAR + 1, GCN_SFAR + 1, delta < 0 ? -1 : 0);
            if (put(t, b, out + p + 3) != 1 || put(t, "s_setpc_b64 s[44:45]", out + p + 4) != 1) {
                free(at), free(lab), free(far), free(out);
                return -1 - i;
            }
            continue;
        }
        if (is_branch(tmp.op))
            tmp.imm = lab[tmp.imm] - (at[i] + 1);
        gcn_encode(t, &tmp, out + at[i]);
    }
    for (i = pos; i < k; i++)
        out[i] = t->fam == GFX942 ? 0xBF800000u /* s_nop */ : 0xBF9F0000u; /* s_code_end */
    free(at), free(lab), free(far);
    *code = (unsigned char *)out;
    *size = k * 4;
    return 0;
}

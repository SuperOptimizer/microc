/* gcn_asm.c - instructions with labels into code (gcn.h). */
#include "gcn.h"
#include <stdlib.h>
#include <string.h>

static int is_branch(int op)
{
    return op == G_S_BRANCH || op == G_S_CBRANCH_SCC0 || op == G_S_CBRANCH_SCC1 || op == G_S_CBRANCH_VCCZ || op == G_S_CBRANCH_VCCNZ ||
           op == G_S_CBRANCH_EXECZ || op == G_S_CBRANCH_EXECNZ;
}

int gcn_assemble(const struct gcn_target *t, const struct gmi *mi, int n, unsigned char **code, int *size)
{
    int i, nl = 0, pos = 0, k;
    int *at, *lab;
    unsigned w[8], *out;
    struct gmi tmp;
    for (i = 0; i < n; i++)
        if (mi[i].op == G_LABEL && mi[i].imm + 1 > nl)
            nl = mi[i].imm + 1;
    at = (int *)malloc(sizeof(int) * (size_t)(n + 1));
    lab = (int *)calloc((size_t)nl + 1, sizeof(int));
    for (i = 0; i < n; i++) {
        at[i] = pos;
        if (mi[i].op == G_LABEL) {
            lab[mi[i].imm] = pos;
            continue;
        }
        k = gcn_encode(t, &mi[i], w);
        if (k < 0) {
            free(at);
            free(lab);
            return -1 - i;
        }
        pos += k;
    }
    /* padding the GPU's instruction prefetch may read past the end: s_code_end (RDNA), 64 bytes and more */
    k = pos + 16;
    k = (k + 15) & ~15;
    out = (unsigned *)calloc((size_t)k, 4);
    for (i = 0; i < n; i++) {
        if (mi[i].op == G_LABEL)
            continue;
        tmp = mi[i];
        if (is_branch(tmp.op))
            tmp.imm = lab[tmp.imm] - (at[i] + 1);
        gcn_encode(t, &tmp, out + at[i]);
    }
    for (i = pos; i < k; i++)
        out[i] = t->fam == GFX942 ? 0xBF800000u /* s_nop */ : 0xBF9F0000u; /* s_code_end */
    free(at);
    free(lab);
    *code = (unsigned char *)out;
    *size = k * 4;
    return 0;
}

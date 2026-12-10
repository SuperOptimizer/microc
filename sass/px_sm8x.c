/* px_sm8x.c - px's instructions (sm_120 text, machine registers) as Ampere (sm_80, sm_86) and Ada (sm_89) have
 * them. docs/sass-ampere-ada.md has what differs and how it was found.
 *
 * px selects, allocates registers and orders for every target in sm_120's instructions (with sm_120's tables:
 * the passes that ask px_asm or the scheduler's table about an instruction see what they know); px_cc turns
 * each line into the target's here before it assembles it with the target's tables. What changes:
 *
 *   IADD d, a, b / IADD d, P, a, b / IADD.X        IADD3 with RZ as the third summand (sm_80 has no IADD)
 *   IADD3 d, PT, PT, a, b, c (and .X, UIADD3)     the carry-outs that are PT are not written on sm_80
 *   IADD.64 d, a, b                               IADD3 / IADD3.X through the scratch predicate P6
 *   ISETP.cc.S64 / .U64                           the lower halves unsigned into P6, then .EX on the upper
 *   MOV.64, SEL.64                                two of each, the halves
 *   VIMNMX                                        IMNMX
 *   LDCU                                          ULDC
 *   BSSY.RECONVERGENT, BSYNC.RECONVERGENT         BSSY, BSYNC
 *   REDG                                          RED
 *   IMAD R, RZ, R, R (a multiplicand RZ)          IMAD.MOV (nvdisasm's name there, the same bits)
 *   QMMA.16832.F32.Ex.Ey d, a, b, c               QMMA ... d, a.ROW, b.COL, c (sm_89 only)
 *   CGAERRBAR                                     NOP (no clusters before sm_90)
 *   WARPSYNC.COLLECTIVE Rm, L / ENDCOLLECTIVE     WARPSYNC Rm / NOP (ptxas -O0's: no collectives there)
 *   LDC R, c[b][0x0]                              LDC R, c[b][RZ] (nvdisasm's spelling)
 *   WARPSYNC.ALL                                  WARPSYNC 0xffffffff
 *   UR79 (warp reductions' scratch)               UR10 (sm_8x has UR0..UR62)
 *   ATOMS.CAST.SPIN P, [a], c, n                  ATOMS.CAST.SPIN n, [a], c, n + ISETP.EQ.U32 P, n, 1
 *
 * Immediates of the 64-bit forms are 32 bits, sign-extended (as sm_120 reads them).
 *
 * sm_100 / sm_103 (SASS_SM10X) have sm_120's text but not its 64-bit integer ALU: px_cc asks here only for
 * what sm_103's table does not take, and the IADD3 written for it states both carry-outs (PT, as ptxas). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sass.h"
#include "px_sm8x.h"

#define MAXO 12

struct op {
    char t[64];        /* as written */
    int neg;           /* '-', '~' or 0 */
    int kind;          /* 'R' register, 'U' uniform register, 'Z' RZ, 'z' URZ, 'I' immediate, 'P' other */
    long reg;
    unsigned long imm; /* 'I': the 32 bits */
};

static int split(char *s, char **o)
{
    int n = 0, d = 0;
    char *p = s;
    if (!*s)
        return 0;
    o[n++] = s;
    for (; *p; p++) {
        if (*p == '[' || *p == '{')
            d++;
        else if (*p == ']' || *p == '}')
            d--;
        else if (!d && *p == ',' && p[1] == ' ') {
            *p = 0;
            if (n == MAXO)
                return -1;
            o[n++] = p + 2;
            p++;
        }
    }
    return n;
}

static void parse(const char *s, struct op *x)
{
    const char *p = s;
    char *e;
    memset(x, 0, sizeof *x);
    sprintf(x->t, "%.60s", s);
    if (*p == '-' || *p == '~')
        x->neg = *p++;
    if (!strcmp(p, "RZ"))
        x->kind = 'Z';
    else if (!strcmp(p, "URZ"))
        x->kind = 'z';
    else if (p[0] == 'R' && p[1] >= '0' && p[1] <= '9' && (x->reg = strtol(p + 1, &e, 10), !*e))
        x->kind = 'R';
    else if (p[0] == 'U' && p[1] == 'R' && p[2] >= '0' && p[2] <= '9' && (x->reg = strtol(p + 2, &e, 10), !*e))
        x->kind = 'U';
    else if (p[0] == '0' && p[1] == 'x' && (x->imm = strtoul(p, &e, 16), !*e))
        x->kind = 'I', x->imm &= 0xffffffffUL;
    else
        x->kind = 'P';
}

/* the 64 bits of an immediate operand: sign-extended, negated where it is written so */
static unsigned long imm64(const struct op *x)
{
    unsigned long v = x->imm & 0x80000000UL ? x->imm | ~0xffffffffUL : x->imm;
    return x->neg == '-' ? 0 - v : v;
}

/* The lower (hi 0) or upper (hi 1) half of a 64-bit operand into b; a register's negation becomes the halves'
   of a two's complement (sub: "-" below, "~" above, the carry does the rest). */
static int half(const struct op *x, int hi, int sub, char *b)
{
    const char *ng = sub ? (hi ? "~" : "-") : "";
    switch (x->kind) {
    case 'R':
        sprintf(b, "%sR%ld", ng, x->reg + hi);
        return 1;
    case 'U':
        sprintf(b, "%sUR%ld", ng, x->reg + hi);
        return 1;
    case 'Z':
        sprintf(b, "RZ");
        return 1;
    case 'z':
        sprintf(b, "URZ");
        return 1;
    case 'I': {
        unsigned long v = imm64(x);
        v = hi ? v >> 32 & 0xffffffffUL : v & 0xffffffffUL;
        if (hi && !v)
            sprintf(b, "RZ");
        else
            sprintf(b, "0x%lx", v);
        return 1;
    }
    }
    return 0;
}

static int isreg(const struct op *x)
{
    return x->kind == 'R' || x->kind == 'Z';
}

int px_sm8x(const char *line, char (*out)[PX_XLINE], char *why)
{
    char buf[PX_XLINE], g[16], *mn, *ops, *o[MAXO], *p;
    struct op x[MAXO];
    int n, i;
    size_t gl = 0;
    sprintf(buf, "%.*s", PX_XLINE - 1, line);
    g[0] = 0;
    if (buf[0] == '@') {
        p = strchr(buf, ' ');
        if (!p || p - buf > 10) {
            sprintf(why, "sm_8x: a guard not understood: %.80s", line);
            return -1;
        }
        gl = (size_t)(p + 1 - buf);
        memcpy(g, buf, gl);
        g[gl] = 0;
    }
    mn = buf + gl;
    /* (the call of the driver's function, px_ra's ra_xcall: sm_120's LEPC R20 takes the distance to the return
       as an immediate, sm_8x's gives its own address; the CALL behind it is the same word on both) */
    if (!strcmp(mn, ".word128 0x000fce0000000000000000001014794e")) {
        sprintf(out[0], "%s.word128 0x000fc00000000000000000000014734e", g);
        sprintf(out[1], "%sIADD3 R20, P%d, R20, 0x40, RZ", g, PX_SM8X_PRED);
        sprintf(out[2], "%sIADD3.X R21, R21, RZ, RZ, P%d, !PT", g, PX_SM8X_PRED);
        return 3;
    }
    /* (UR0 .. UR62 there: UR63 is URZ) */
    while ((p = strstr(mn, "UR63")) != 0 && (p[4] < '0' || p[4] > '9')) {
        memmove(p + 3, p + 4, strlen(p + 4) + 1);
        p[2] = 'Z';
    }
    /* (UR79, px_isel's for what a warp reduction brings, is past sm_8x's UR62: UR10, which only SYNCS
       names, an instruction from sm_90 on) */
    while ((p = strstr(mn, "UR79")) != 0 && (p[4] < '0' || p[4] > '9'))
        p[2] = '1', p[3] = '0';
    ops = strchr(mn, ' ');
    if (ops)
        *ops++ = 0;
    else
        ops = mn + strlen(mn);
    n = split(ops, o);
    if (n < 0) {
        sprintf(why, "sm_8x: too many operands: %.80s", line);
        return -1;
    }
    for (i = 0; i < n; i++)
        parse(o[i], &x[i]);

    if (!strcmp(mn, "IADD") || !strcmp(mn, "IADD.X")) {
        /* IADD d, [P,] a, b    IADD.X d, [P,] a, b, Pc */
        int co = mn[4] == '.' ? n == 5 : n == 4, k = 1 + co;
        char cop[24];
        sprintf(cop, "%s%s", co ? o[1] : SASS_SM10X ? "PT" : "", co || SASS_SM10X ? (SASS_SM10X ? ", PT, " : ", ") : "");
        if (mn[4] == '.')
            sprintf(out[0], "%sIADD3.X %s, %s%s, %s, RZ, %s, !PT", g, o[0], cop, o[k], o[k + 1], o[k + 2]);
        else
            sprintf(out[0], "%sIADD3 %s, %s%s, %s, RZ", g, o[0], cop, o[k], o[k + 1]);
        return 1;
    }
    if (!strcmp(mn, "IADD.64")) {
        /* d = a + b by halves, the carry in P6: the operand that only the second slot takes (a constant, a
           uniform register) goes there */
        struct op *a = &x[1], *b = &x[2];
        char al[40], ah[40], bl[40], bh[40], dh[40];
        if (n != 3 || x[0].kind != 'R' || (a->neg && b->neg)) goto no;
        if (!isreg(a) && isreg(b)) {
            struct op *t = a;
            a = b, b = t;
        }
        if (!isreg(a) || !half(a, 0, a->neg == '-', al) || !half(a, 1, a->neg == '-', ah) ||
            !half(b, 0, b->neg == '-' && b->kind != 'I', bl) || !half(b, 1, b->neg == '-' && b->kind != 'I', bh))
            goto no;
        sprintf(dh, "R%ld", x[0].reg + 1);
        sprintf(out[0], "%sIADD3 %s, P%d, %s%s, %s, RZ", g, o[0], PX_SM8X_PRED, SASS_SM10X ? "PT, " : "", al, bl);
        sprintf(out[1], "%sIADD3.X %s, %s%s, %s, RZ, P%d, !PT", g, dh, SASS_SM10X ? "PT, PT, " : "", ah, bh, PX_SM8X_PRED);
        return 2;
    }
    if (!strcmp(mn, "IADD3") || !strcmp(mn, "IADD3.X") || !strcmp(mn, "UIADD3") || !strcmp(mn, "UIADD3.X")) {
        /* the carry-outs that are PT go; the carry-ins of .X stay */
        const char *pt = mn[0] == 'U' ? "UPT" : "PT";
        int k = 0;
        if (n < 6) goto same;
        k = sprintf(out[0], "%s%s %s", g, mn, o[0]);
        if (strcmp(o[1], pt) || strcmp(o[2], pt))
            k += sprintf(out[0] + k, ", %s", o[1]);
        if (strcmp(o[2], pt))
            k += sprintf(out[0] + k, ", %s", o[2]);
        for (i = 3; i < n; i++)
            k += sprintf(out[0] + k, ", %s", o[i]);
        return 1;
    }
    if (!strcmp(mn, "MOV.64") || !strcmp(mn, "SEL.64")) {
        int sel = mn[0] == 'S', last = sel ? 3 : 2;
        struct op *a = &x[1], *b = &x[2];
        char al[40], ah[40], bl[40], bh[40], pr[24];
        if (n != last + sel || x[0].kind != 'R') goto no;
        if (sel) {
            sprintf(pr, "%s", o[3]);
            if (!isreg(a) && isreg(b)) {
                /* (a constant only in the second place: the other way round under the other condition) */
                struct op *t = a;
                a = b, b = t;
                if (pr[0] == '!')
                    memmove(pr, pr + 1, strlen(pr));
                else
                    sprintf(pr, "!%s", o[3]);
            }
            if (!half(b, 0, 0, bl) || !half(b, 1, 0, bh)) goto no;
        }
        if ((a->neg && a->kind != 'I') || (sel && b->neg && b->kind != 'I') || !half(a, 0, 0, al) || !half(a, 1, 0, ah)) goto no;
        if (sel) {
            sprintf(out[0], "%sSEL R%ld, %s, %s, %s", g, x[0].reg, al, bl, pr);
            sprintf(out[1], "%sSEL R%ld, %s, %s, %s", g, x[0].reg + 1, ah, bh, pr);
        } else {
            sprintf(out[0], "%sMOV R%ld, %s", g, x[0].reg, al);
            sprintf(out[1], "%sMOV R%ld, %s", g, x[0].reg + 1, ah);
        }
        return 2;
    }
    if (!strncmp(mn, "ISETP.", 6) && (strstr(mn, ".S64.") || strstr(mn, ".U64."))) {
        /* ISETP.cc.S64.op P, Q, a, b, R: the lower halves compared without sign into P6, the upper ones
           with it (or without, .U64) and P6 for where they are equal */
        char cc[16], bop[16], al[40], ah[40], bl[40], bh[40];
        const char *w = strstr(mn, "64.");
        int u = strstr(mn, ".U64.") != 0;
        if (n != 5 || strcmp(o[1], "PT") || x[2].neg || x[3].neg || !isreg(&x[2]) ||
            sscanf(mn + 6, "%15[A-Z]", cc) != 1 || sscanf(w + 3, "%15[A-Z]", bop) != 1 ||
            !half(&x[2], 0, 0, al) || !half(&x[2], 1, 0, ah) || !half(&x[3], 0, 0, bl) || !half(&x[3], 1, 0, bh))
            goto no; /* (b a uniform pair too: both compares have that form, the table's .U32 and .EX with UR) */
        sprintf(out[0], "%sISETP.%s.U32.AND P%d, PT, %s, %s, PT", g, cc, PX_SM8X_PRED, al, bl);
        sprintf(out[1], "%sISETP.%s%s.%s.EX %s, PT, %s, %s, %s, P%d", g, cc, u ? ".U32" : "", bop, o[0], ah, bh, o[4], PX_SM8X_PRED);
        return 2;
    }
    if (!strncmp(mn, "VIMNMX", 6)) {
        /* (sm_10x: VIMNMX d, PT, PT, a, b, p, as ptxas writes it there) */
        if (SASS_SM10X && mn[6] != '3')
            sprintf(out[0], "%sVIMNMX%s %s, PT, PT", g, !strncmp(mn + 6, ".U32", 4) ? ".U32" : "", o[0]);
        else
            sprintf(out[0], "%sIMNMX%s %s", g, !strncmp(mn + 6, ".U32", 4) ? ".U32" : "", o[0]);
        for (i = 1; i < n; i++)
            sprintf(out[0] + strlen(out[0]), ", %s", o[i]);
        return 1;
    }
    if (!strncmp(mn, "LDCU", 4)) {
        sprintf(out[0], "%sULDC%s %s", g, mn + 4, o[0]);
        for (i = 1; i < n; i++)
            sprintf(out[0] + strlen(out[0]), ", %s", o[i]);
        return 1;
    }
    if ((!strcmp(mn, "IMAD") || !strcmp(mn, "IMAD.U32")) && n == 4 && isreg(&x[1]) && isreg(&x[2]) &&
        (x[1].kind == 'Z' || x[2].kind == 'Z')) {
        /* (the same instruction, called IMAD.MOV there) */
        sprintf(out[0], "%sIMAD.MOV%s %s, %s, %s, %s", g, mn + 4, o[0], o[1], o[2], o[3]);
        return 1;
    }
    if (!strcmp(mn, "WARPSYNC.COLLECTIVE") && n == 2) {
        /* (no collectives there: ptxas -O0 makes the warp's threads of the mask meet, then the operation) */
        sprintf(out[0], "%sWARPSYNC %s", g, o[0]);
        return 1;
    }
    if (!strncmp(mn, "QMMA.16832.F32.E", 16) && n == 4) {
        /* (sm_89's fp8 product names the layouts, as IMMA does on both) */
        sprintf(out[0], "%s%s %s, %s.ROW, %s.COL, %s", g, mn, o[0], o[1], o[2], o[3]);
        return 1;
    }
    if (!strcmp(mn, "CGAERRBAR")) {
        sprintf(out[0], "%sNOP", g); /* (no clusters before sm_90) */
        return 1;
    }
    if (!strcmp(mn, "ENDCOLLECTIVE")) {
        sprintf(out[0], "%sNOP", g);
        return 1;
    }
    if (!strncmp(mn, "LDC", 3) && n == 2 && (p = strstr(o[1], "][0x0]")) != 0 && !p[6]) {
        /* (nvdisasm's c[0x0][RZ]: an offset 0 without an index register) */
        sprintf(out[0], "%s%s %s, %.*s][RZ]", g, mn, o[0], (int)(p - o[1]), o[1]);
        return 1;
    }
    if (!strcmp(mn, "WARPSYNC.ALL")) {
        /* (px's way of bringing the warp together before BAR.SYNC and what the warp does as one) */
        sprintf(out[0], "%sWARPSYNC 0xffffffff", g);
        return 1;
    }
    if (!strncmp(mn, "ATOMS.CAST.SPIN", 15) && n == 4 && x[0].kind == 'P' && x[3].kind == 'R') {
        /* ATOMS.CAST.SPIN P, [a], old, new: there the success (1) goes to a register, ptxas's the new value's
           (px's spin loops compute the new value again for each try, it is dead after) */
        sprintf(out[0], "%sATOMS.CAST.SPIN%s %s, %s, %s, %s", g, mn + 15, o[3], o[1], o[2], o[3]);
        sprintf(out[1], "%sISETP.EQ.U32.AND %s, PT, %s, 0x1, PT", g, o[0], o[3]);
        return 2;
    }
    if (!strcmp(mn, "BSSY.RECONVERGENT") || !strcmp(mn, "BSYNC.RECONVERGENT"))
        mn[mn[2] == 'S' ? 4 : 5] = 0;
    else if (!strncmp(mn, "REDG.", 5))
        memmove(mn + 3, mn + 4, strlen(mn + 4) + 1);
same:
    sprintf(out[0], "%s%s", g, mn);
    for (i = 0; i < n; i++)
        sprintf(out[0] + strlen(out[0]), "%s%s", i ? ", " : " ", o[i]);
    return 1;
no:
    sprintf(why, "sm_8x: no form for %.100s", line);
    return -1;
}

/* gcn.h - AMD GPU machine code: the instructions (gcn_optab.h), operands, and the encoders of each family
   (RDNA2 gfx10.3 first; RDNA3 gfx11, RDNA4 gfx12 and CDNA3 gfx942 use the same tables). */
#ifndef AMD_GCN_H
#define AMD_GCN_H

enum { GF_SOP2, GF_SOPK, GF_SOP1, GF_SOPC, GF_SOPP, GF_SMEM, GF_VOP2, GF_VOP1, GF_VOPC, GF_VOP3, GF_VOP3B, GF_VOP3P, GF_DS, GF_GLOBAL, GF_FLAT, GF_MUBUF };

#define G(fmt, name, a, b, c, d, na, nb, nc, nd) G_##name,
enum { G_NONE = 0,
#include "gcn_optab.h"
       G_LABEL, /* a place: imm is its number */
       G_COUNT };
#undef G

/* families */
enum { GFX10 = 0, GFX11 = 1, GFX12 = 2, GFX942 = 3 };

struct gcn_target {
    int fam;
    unsigned gfxv;      /* 100306 ... */
    int wave;           /* 32 or 64 */
    int maxsgpr;        /* addressable SGPRs, not counting VCC */
    int maxvgpr;
    int vfile, simds, vgran; /* a SIMD's VGPRs (each lane), the SIMDs a workgroup runs on, the granule a wave gets them in */
    const char *name;   /* gfx1036 */
};
int gcn_target_of(unsigned gfxv, struct gcn_target *t);
/* the most VGPRs a wave of a workgroup of n threads may have, all its waves resident at once (a barrier waits for them all) */
int gcn_vbudget(const struct gcn_target *t, unsigned n);

struct gcn_opinfo {
    unsigned char fmt;
    short op[4];
    const char *name[4];
};
extern const struct gcn_opinfo gcn_ops[G_COUNT];

/* operand codes: the 9-bit source encoding, and above it registers not yet allocated */
#define GCN_SFAR 44          /* s[44:45]: the assembler's, for branches too far (gcn_asm.c) */
#define GR_S(n) (n)          /* s0 ... s105 */
#define GR_VCC 106
#define GR_VCC_HI 107
#define GR_M0 124
#define GR_NULL 125
#define GR_EXEC 126
#define GR_EXEC_HI 127
#define GR_ZERO 128
#define GR_INT(i) ((i) >= 0 ? 128 + (i) : 192 - (i)) /* -16 ... 64 */
#define GR_F05 240
#define GR_FM05 241
#define GR_F1 242
#define GR_FM1 243
#define GR_F2 244
#define GR_FM2 245
#define GR_F4 246
#define GR_FM4 247
#define GR_SCC 253
#define GR_LIT 255
#define GR_V(n) (256 + (n))
#define GR_ISV(r) ((r) >= 256 && (r) < 512)
#define GR_ISS(r) ((r) >= 0 && (r) < 128)
/* virtual registers (gcn_isel / gcn_ra) */
#define GR_VV(n) (0x100000 + (n)) /* a virtual VGPR (of 1, 2, 4 ... dwords: the operand's width) */
#define GR_VS(n) (0x4000000 + (n)) /* a virtual SGPR */
#define GR_ISVV(r) ((r) >= 0x100000 && (r) < 0x4000000)
#define GR_ISVS(r) ((r) >= 0x4000000 && (r) < 0x7000000)
#define GR_NONE (-1)

struct gmi {
    unsigned short op;
    unsigned char nd, ns;   /* operands: d[0] the result (vdst/sdst/sdata), d[1] a VOP3B's carry out */
    unsigned char dw[2], sw[4]; /* their widths in dwords */
    int d[2], s[4];
    unsigned lit;           /* the literal, where an s[] is GR_LIT */
    int imm;                /* SOPK/SOPP simm16, SMEM/DS/GLOBAL offset, a branch's label */
    unsigned char neg, abs, clamp, omod, opsel, opsel_hi, neg_hi;
    unsigned char glc, slc, dlc, e64, off1; /* off1: ds_read2/write2's second offset */
    unsigned char saddr;    /* GLOBAL: s[1] is a 64-bit SGPR base and s[0] a 32-bit offset in a VGPR */
};

/* Encodes mi for t into w (at most 4 dwords); returns the dwords, 0 if it cannot. Branches: imm is the
   distance in dwords from the instruction after it (gcn_asm resolves labels). */
int gcn_encode(const struct gcn_target *t, const struct gmi *mi, unsigned *w);
/* The instruction in the assembler's syntax (LLVM's), for listings and the check against an assembler. */
int gcn_print(const struct gcn_target *t, const struct gmi *mi, char *buf, int cap);

/* gcn_parse.c: one line of assembler text into mi (labels: their numbers from label()); 0, or -1 and *err */
int gcn_parse(const struct gcn_target *t, const char *line, struct gmi *m, int (*label)(void *, const char *), void *ctx, const char **err);

/* gcn_asm.c: a sequence of instructions with G_LABEL places into code: branches resolved, s_code_end padding.
   Returns the bytes written into *code (malloc'ed). */
int gcn_assemble(const struct gcn_target *t, const struct gmi *mi, int n, unsigned char **code, int *size);

#endif

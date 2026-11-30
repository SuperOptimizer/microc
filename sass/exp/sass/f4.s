// one fp4 product on the tensor cores: C[16][8] = A[16][64] B[64][8], e2m1 nibbles, a scale for every 32 K
.kernel k_f4
.param 8
.param 8
.param 8
.param 8
.param 8
.maxntid 32 1 1
.regs 16
    LDC R1, c[0x0][0x37c]
    LDCU.64 UR4, c[0x0][0x358]
    S2R R0, SR_TID.X
    LDC.64 R2, c[0x0][0x380]
    IMAD.WIDE.U32 R2, R0, 0x10, R2
    LDG.E.128 R8, desc[UR4][R2.64]
    LDC.64 R2, c[0x0][0x388]
    IMAD.WIDE.U32 R2, R0, 0x8, R2
    LDG.E.64 R12, desc[UR4][R2.64]
    LDC.64 R2, c[0x0][0x390]
    IMAD.WIDE.U32 R2, R0, 0x4, R2
    LDG.E R14, desc[UR4][R2.64]
    LDC.64 R2, c[0x0][0x398]
    IMAD.WIDE.U32 R2, R0, 0x4, R2
    LDG.E R15, desc[UR4][R2.64]
    IADD R4, RZ, RZ
    IADD R5, RZ, RZ
    IADD R6, RZ, RZ
    IADD R7, RZ, RZ
    OMMA.SF.16864.F32.E2M1.E2M1.E8 R4, R8, R12, R4, R14, R15, URZ
    LDC.64 R2, c[0x0][0x3a0]
    IMAD.WIDE.U32 R2, R0, 0x10, R2
    STG.E.128 desc[UR4][R2.64], R4
    EXIT

// out[cta*64+tid] = n + idx, by a loop that adds one n times (tests a label and a branch)
.kernel k_t
.param 8
.param 4
.maxntid 64 1 1
.regs 8
    LDC R1, c[0x0][0x37c]
    LDCU.64 UR4, c[0x0][0x358]
    LDC.64 R2, c[0x0][0x380]
    LDC R0, c[0x0][0x388]
    S2R R4, SR_TID.X
    S2R R5, SR_CTAID.X
    LEA R4, R5, R4, 0x6
    IMAD.WIDE.U32 R6, R4, 0x4, RZ
    IADD R5, R4, RZ
    ISETP.EQ.U32.AND P0, PT, R0, RZ, PT
    @P0 BRA .Ldone
.Lloop:
    IADD R5, R5, 0x1
    IADD R0, R0, -0x1
    ISETP.NE.U32.AND P0, PT, R0, RZ, PT
    @P0 BRA .Lloop
.Ldone:
    IADD.64 R2, R2, R6
    STG.E desc[UR4][R2.64], R5
    EXIT

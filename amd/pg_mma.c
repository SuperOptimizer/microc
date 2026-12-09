/* pg_mma.c (included by pg_lower.c) - the warp's matrix instructions without matrix hardware: ldmatrix, movmatrix
   and mma.sync done by the lanes themselves, each fetching what it needs from the others (ds_bpermute) and adding
   the products. This is the lowering every target has; a target's own (WMMA, MFMA) replaces lower_mma there.

   The fragments are PTX's (the PTX ISA's figures for m16n8kK and m8n8): lane l, g = l / 4, t = l % 4, a register
   holding n = 32 / bits elements. A (16 x K, row): a[2j + h] holds row g + 8h, k = 4nj + nt .. + n - 1. B (K x 8,
   col): b[j] holds those k of column g. C, D (16 x 8): c[2h + e] is row g + 8h, column 2t + e (f32, s32; an f16 C
   packs e = 0, 1 in c[h]). So D(g + 8h, 2t + e) = C + the sum over j and q (0 .. 3) of the dot of a[2j + h] of lane
   4g + q with b[j] of lane 4(2t + e) + q. */

/* the lane, in a temporary */
static int laneid(struct pg_ctx *c)
{
    int l = T(c, 1);
    E(c, "v_mbcnt_lo_u32_b32 %s, -1, 0", R1(l));
    return l;
}

enum { MK_F16, MK_BF16, MK_TF32, MK_S8, MK_U8, MK_E4M3, MK_E5M2 };

/* the 8-bit floats of x as f16: bytes 0, 1 in lo and 2, 3 in hi. e5m2 is an f16's top byte; e4m3's bits go to
   the f16's with its exponent 8 short (the value / 256: exact, subnormals too; dot2's products are then / 65536) */
static void f8pairs(struct pg_ctx *c, int k, int x, int lo, int hi)
{
    int t = T(c, 1), u = T(c, 1);
    if (k == MK_E5M2) {
        E(c, "v_perm_b32 %s, 0, %s, 0x010c000c", R1(lo), R1(x)); /* bytes: 0 -> 1, 1 -> 3, the rest 0 */
        E(c, "v_perm_b32 %s, 0, %s, 0x030c020c", R1(hi), R1(x));
        return;
    }
    E(c, "v_and_b32 %s, 0x80808080, %s", R1(t), R1(x));        /* signs */
    E(c, "v_and_b32 %s, 0x7f7f7f7f, %s", R1(u), R1(x));        /* the rest */
    /* element b: sign << (8 + 8b') , rest << (7 + 8b'), b' its place in the f16 pair (bit 16 for the second) */
    E(c, "v_perm_b32 %s, 0, %s, 0x010c000c", R1(lo), R1(t));
    E(c, "v_perm_b32 %s, 0, %s, 0x030c020c", R1(hi), R1(t));
    {
        int a = T(c, 1), b = T(c, 1);
        E(c, "v_perm_b32 %s, 0, %s, 0x0c010c00", R1(a), R1(u));  /* rest bytes 0, 1 at 0 and 2 */
        E(c, "v_perm_b32 %s, 0, %s, 0x0c030c02", R1(b), R1(u));
        E(c, "v_lshl_or_b32 %s, %s, 7, %s", R1(lo), R1(a), R1(lo));
        E(c, "v_lshl_or_b32 %s, %s, 7, %s", R1(hi), R1(b), R1(hi));
    }
}

/* d += the dot of the registers a and b (their elements of kind k) */
static void dot2(struct pg_ctx *c, int k, int d, int a, int b)
{
    if (k == MK_F16) {
        E(c, "v_dot2_f32_f16 %s, %s, %s, %s", R1(d), R1(a), R1(b), R1(d));
        return;
    }
    if (k == MK_S8 || k == MK_U8) {
        E(c, "%s %s, %s, %s, %s", k == MK_S8 ? "v_dot4_i32_i8" : "v_dot4_u32_u8", R1(d), R1(a), R1(b), R1(d));
        return;
    }
    if (k == MK_E4M3 || k == MK_E5M2) {
        int al = T(c, 1), ah = T(c, 1), bl = T(c, 1), bh = T(c, 1), z = T(c, 1);
        f8pairs(c, k, a, al, ah);
        f8pairs(c, k, b, bl, bh);
        if (k == MK_E5M2) {
            E(c, "v_dot2_f32_f16 %s, %s, %s, %s", R1(d), R1(al), R1(bl), R1(d));
            E(c, "v_dot2_f32_f16 %s, %s, %s, %s", R1(d), R1(ah), R1(bh), R1(d));
            return;
        }
        E(c, "v_dot2_f32_f16 %s, %s, %s, 0", R1(z), R1(al), R1(bl));
        E(c, "v_dot2_f32_f16 %s, %s, %s, %s", R1(z), R1(ah), R1(bh), R1(z));
        E(c, "v_fmac_f32 %s, 0x47800000, %s", R1(d), R1(z)); /* 65536 */
        return;
    }
    if (k == MK_TF32) { /* (the device ignores the 13 bits tf32 has not) */
        int x = T(c, 1), y = T(c, 1);
        E(c, "v_and_b32 %s, 0xffffe000, %s", R1(x), R1(a));
        E(c, "v_and_b32 %s, 0xffffe000, %s", R1(y), R1(b));
        E(c, "v_fmac_f32 %s, %s, %s", R1(d), R1(x), R1(y));
        return;
    }
    {
        int x = T(c, 1), y = T(c, 1);
        E(c, "v_lshlrev_b32 %s, 16, %s", R1(x), R1(a));
        E(c, "v_lshlrev_b32 %s, 16, %s", R1(y), R1(b));
        E(c, "v_fmac_f32 %s, %s, %s", R1(d), R1(x), R1(y));
        E(c, "v_and_b32 %s, 0xffff0000, %s", R1(x), R1(a));
        E(c, "v_and_b32 %s, 0xffff0000, %s", R1(y), R1(b));
        E(c, "v_fmac_f32 %s, %s, %s", R1(d), R1(x), R1(y));
    }
}

static void lower_mma(struct pg_ctx *c, const struct opn *o)
{
    const char *td = otype(o, 0), *ta = otype(o, 1), *tb = otype(o, 2), *tc = otype(o, 3);
    int K = has(o, "m16n8k32") ? 32 : has(o, "m16n8k16") ? 16 : has(o, "m16n8k8") ? 8 : 0;
    int kind = !strcmp(ta, "f16") ? MK_F16 : !strcmp(ta, "bf16") ? MK_BF16 : !strcmp(ta, "tf32") ? MK_TF32 : !strcmp(ta, "s8") ? MK_S8 : !strcmp(ta, "u8") ? MK_U8 : !strcmp(ta, "e4m3") ? MK_E4M3 : !strcmp(ta, "e5m2") ? MK_E5M2 : -1;
    int epr = kind == MK_TF32 ? 1 : kind >= MK_S8 ? 4 : 2, KR = K / (4 * epr), ints = kind == MK_S8 || kind == MK_U8;
    int dv[4], av[4], bv[2], cv[4], nd, na, nb, nc, acc[4], lane, ga, tb4, q, j, h, e, x;
    if (!K || kind < 0 || has(o, "sp") || strcmp(ta, tb) || (KR != 1 && KR != 2) || !has(o, "row") || !has(o, "col") ||
        (ints ? strcmp(td, "s32") || strcmp(tc, "s32") || has(o, "satfinite")
              : (strcmp(td, "f32") && strcmp(td, "f16")) || (strcmp(tc, "f32") && strcmp(tc, "f16")) || (kind != MK_F16 && (strcmp(td, "f32") || strcmp(tc, "f32")))))
        unsupported(c, o->buf);
    nd = members(c, A(c, 0), dv, 4, 1);
    na = members(c, A(c, 1), av, 4, 0);
    nb = members(c, A(c, 2), bv, 4, 0);
    nc = members(c, A(c, 3), cv, 4, 0);
    if (na != 2 * KR || nb != KR || nd != (td[1] != '1' ? 4 : 2) || nc != (tc[1] != '1' ? 4 : 2))
        unsupported(c, o->buf);
    for (x = 0; x < 4; x++)
        acc[x] = T(c, 1);
    if (tc[1] != '1')
        for (x = 0; x < 4; x++)
            E(c, "v_mov_b32 %s, %s", R1(acc[x]), R1(cv[x]));
    else
        for (h = 0; h < 2; h++) {
            int t = T(c, 1);
            E(c, "v_cvt_f32_f16 %s, %s", R1(acc[2 * h]), R1(cv[h]));
            E(c, "v_lshrrev_b32 %s, 16, %s", R1(t), R1(cv[h]));
            E(c, "v_cvt_f32_f16 %s, %s", R1(acc[2 * h + 1]), R1(t));
        }
    /* ga: lane 4g's byte address for ds_bpermute; tb4: lane 8t's */
    lane = laneid(c);
    ga = T(c, 1);
    tb4 = T(c, 1);
    E(c, "v_and_b32 %s, 28, %s", R1(ga), R1(lane));
    E(c, "v_lshlrev_b32 %s, 2, %s", R1(ga), R1(ga));
    E(c, "v_and_b32 %s, 3, %s", R1(tb4), R1(lane));
    E(c, "v_lshlrev_b32 %s, 5, %s", R1(tb4), R1(tb4));
    for (q = 0; q < 4; q++) {
        int aq[4], bq[2][2], pa = T(c, 1), pb[2];
        E(c, "v_add_nc_u32 %s, %d, %s", R1(pa), 4 * q, R1(ga));
        for (e = 0; e < 2; e++) {
            pb[e] = T(c, 1);
            E(c, "v_add_nc_u32 %s, %d, %s", R1(pb[e]), 16 * e + 4 * q, R1(tb4));
        }
        for (j = 0; j < KR; j++)
            for (h = 0; h < 2; h++) {
                aq[2 * j + h] = T(c, 1);
                E(c, "ds_bpermute_b32 %s, %s, %s", R1(aq[2 * j + h]), R1(pa), R1(av[2 * j + h]));
            }
        for (j = 0; j < KR; j++)
            for (e = 0; e < 2; e++) {
                bq[j][e] = T(c, 1);
                E(c, "ds_bpermute_b32 %s, %s, %s", R1(bq[j][e]), R1(pb[e]), R1(bv[j]));
            }
        E(c, "s_waitcnt lgkmcnt(0)");
        for (j = 0; j < KR; j++)
            for (h = 0; h < 2; h++)
                for (e = 0; e < 2; e++)
                    dot2(c, kind, acc[2 * h + e], aq[2 * j + h], bq[j][e]);
    }
    if (td[1] != '1')
        for (x = 0; x < 4; x++)
            E(c, "v_mov_b32 %s, %s", R1(dv[x]), R1(acc[x]));
    else
        for (h = 0; h < 2; h++) {
            int lo = T(c, 1), hi = T(c, 1);
            E(c, "v_cvt_f16_f32 %s, %s", R1(lo), R1(acc[2 * h]));
            E(c, "v_cvt_f16_f32 %s, %s", R1(hi), R1(acc[2 * h + 1]));
            E(c, "v_and_b32 %s, 0xffff, %s", R1(lo), R1(lo));
            E(c, "v_lshl_or_b32 %s, %s, 16, %s", R1(dv[h]), R1(hi), R1(lo));
        }
}

/* ldmatrix.sync.aligned.m8n8.x{1,2,4}[.trans].shared.b16: matrix i's rows are at the addresses of lanes 8i .. 8i + 7;
   lane l gets of it row l / 4, columns 2(l % 4), +1 (.trans: column l / 4, rows 2(l % 4), +1) */
static void lower_ldmatrix(struct pg_ctx *c, const struct opn *o)
{
    int dv[4], n = members(c, A(c, 0), dv, 4, 1), tr = has(o, "trans"), i, lane, row, sub, ad, base;
    long long off;
    if (!has(o, "m8n8") || !has(o, "b16") || (n != 1 && n != 2 && n != 4))
        unsupported(c, o->buf);
    base = maddr(c, A(c, 1), SP_SHARED, &off, 0, 0);
    ad = T(c, 1);
    E(c, "v_add_nc_u32 %s, %d, %s", R1(ad), (int)off, R1(base));
    lane = laneid(c);
    row = T(c, 1);
    sub = T(c, 1);
    E(c, "v_lshrrev_b32 %s, 2, %s", R1(row), R1(lane)); /* l / 4 */
    E(c, "v_and_b32 %s, 3, %s", R1(sub), R1(lane));     /* l % 4 */
    for (i = 0; i < n; i++) {
        int p = T(c, 1), r0 = T(c, 1);
        if (!tr) {
            E(c, "v_add_nc_u32 %s, %d, %s", R1(p), 8 * i, R1(row));
            E(c, "v_lshlrev_b32 %s, 2, %s", R1(p), R1(p));
            E(c, "ds_bpermute_b32 %s, %s, %s", R1(r0), R1(p), R1(ad));
            E(c, "s_waitcnt lgkmcnt(0)");
            E(c, "v_lshl_add_u32 %s, %s, 2, %s", R1(r0), R1(sub), R1(r0));
            if (dv[i] >= 0) {
                E(c, "ds_read_b32 %s, %s", R1(dv[i]), R1(r0));
                E(c, "s_waitcnt lgkmcnt(0)");
            }
        } else {
            int p1 = T(c, 1), r1 = T(c, 1), lo = T(c, 1), hi = T(c, 1);
            E(c, "v_lshl_add_u32 %s, %s, 1, %d", R1(p), R1(sub), 8 * i); /* lane 8i + 2(l % 4) */
            E(c, "v_lshlrev_b32 %s, 2, %s", R1(p), R1(p));
            E(c, "v_add_nc_u32 %s, 4, %s", R1(p1), R1(p));
            E(c, "ds_bpermute_b32 %s, %s, %s", R1(r0), R1(p), R1(ad));
            E(c, "ds_bpermute_b32 %s, %s, %s", R1(r1), R1(p1), R1(ad));
            E(c, "s_waitcnt lgkmcnt(0)");
            E(c, "v_lshl_add_u32 %s, %s, 1, %s", R1(r0), R1(row), R1(r0));
            E(c, "v_lshl_add_u32 %s, %s, 1, %s", R1(r1), R1(row), R1(r1));
            E(c, "ds_read_u16 %s, %s", R1(lo), R1(r0));
            E(c, "ds_read_u16 %s, %s", R1(hi), R1(r1));
            E(c, "s_waitcnt lgkmcnt(0)");
            if (dv[i] >= 0)
                E(c, "v_lshl_or_b32 %s, %s, 16, %s", R1(dv[i]), R1(hi), R1(lo));
        }
    }
}

/* movmatrix.sync.aligned.m8n8.trans.b16: element (r, c) is in lane 4r + c / 2, half c % 2; lane l wants (2(l % 4),
   l / 4) and (2(l % 4) + 1, l / 4) */
static void lower_movmatrix(struct pg_ctx *c, const struct opn *o)
{
    int d = dst(c, A(c, 0)), a = opv(c, A(c, 1), 1), lane, p0 = T(c, 1), p1 = T(c, 1), s = T(c, 1), v0 = T(c, 1), v1 = T(c, 1);
    if (!has(o, "trans") || !has(o, "m8n8"))
        unsupported(c, o->buf);
    lane = laneid(c);
    E(c, "v_and_b32 %s, 3, %s", R1(p0), R1(lane));
    E(c, "v_lshrrev_b32 %s, 3, %s", R1(p1), R1(lane));
    E(c, "v_lshl_add_u32 %s, %s, 3, %s", R1(p0), R1(p0), R1(p1));  /* 8(l % 4) + l / 8 */
    E(c, "v_lshlrev_b32 %s, 2, %s", R1(p0), R1(p0));
    E(c, "v_add_nc_u32 %s, 16, %s", R1(p1), R1(p0));              /* (the next row: 4 lanes on) */
    E(c, "ds_bpermute_b32 %s, %s, %s", R1(v0), R1(p0), R1(a));
    E(c, "ds_bpermute_b32 %s, %s, %s", R1(v1), R1(p1), R1(a));
    E(c, "s_waitcnt lgkmcnt(0)");
    E(c, "v_bfe_u32 %s, %s, 2, 1", R1(s), R1(lane));
    E(c, "v_lshlrev_b32 %s, 4, %s", R1(s), R1(s));               /* the half: 16 (l / 4) % 2 */
    E(c, "v_lshrrev_b32 %s, %s, %s", R1(v0), R1(s), R1(v0));
    E(c, "v_lshrrev_b32 %s, %s, %s", R1(v1), R1(s), R1(v1));
    E(c, "v_and_b32 %s, 0xffff, %s", R1(v0), R1(v0));
    E(c, "v_lshl_or_b32 %s, %s, 16, %s", R1(d), R1(v1), R1(v0));
}

/* The instructions that are more than a line of C: conversions with modifiers, floating point with rounding
   modes and half precision, atomics, the warp-synchronous instructions (shuffles, votes, the tensor-core
   matrix products and loads), and the functions a module may call without defining them. */
#include "ptx.h"
#include <sys/time.h>
#include <math.h>

#define NOSLOT 0x7fffffff

static u32 ftz32(u32 x) { return (x & 0x7f800000U) ? x : x & 0x80000000U; }

/* ---- cvt ---- */

static const McFmt *small_fmt(int t)
{
    switch (t) {
    case T_E4M3X2:
        return &mc_fmt_e4m3;
    case T_E5M2X2:
        return &mc_fmt_e5m2;
    case T_E2M1X2:
        return &mc_fmt_e2m1;
    case T_E2M3X2:
        return &mc_fmt_e2m3;
    case T_E3M2X2:
        return &mc_fmt_e3m2;
    }
    return 0;
}

static int tbits_(int t) { return mc_tbits(t); }
static int is_int(int t) { return t >= T_B8 && t <= T_S64; }
static int is_sint(int t) { return t >= T_S8 && t <= T_S64; }

/* a value into one of the 16-bit formats, with the modifiers of cvt */
static u32 enc_half(const McFmt *f, double v, u32 spec)
{
    int rm = (int)(spec >> 10 & 7), satf = (int)(spec >> 17 & 1), relu = (int)(spec >> 16 & 1), pzo = (int)(spec >> 18 & 1);
    u32 r, sbit = 1U << (f->ebits + f->mbits);
    if (relu && v != v)
        return f->nancode ? f->nancode : f->maxcode;
    r = mc_enc(f, v, rm, satf);
    if (relu && (r & sbit))
        r = 0;
    if (pzo && r == sbit)
        r = 0;
    return r;
}

static double dec_any(int t, u32 bits)
{
    switch (t) {
    case T_F16:
        return (double)mc_h2f_tab[bits & 0xffff];
    case T_BF16:
        return (double)mc_bitsf(bits << 16);
    }
    return 0;
}

/* 0 if the conversion exists; *out gets the result. */
static int cvt_do(u32 spec, u64 a, u64 b, u64 *out)
{
    int dt = (int)(spec & 31), st = (int)(spec >> 5 & 31), rm = (int)(spec >> 10 & 7), irnd = (int)(spec >> 13 & 1);
    int ftz = (int)(spec >> 14 & 1), sat = (int)(spec >> 15 & 1), relu = (int)(spec >> 16 & 1), satf = (int)(spec >> 17 & 1);
    int rbc = (int)(spec >> 19 & 3), two = (int)(spec >> 22 & 1), rb = rbc == 0 ? 8 : rbc == 1 ? 16 : rbc == 2 ? 32 : 64;
    int sb = tbits_(st), db = tbits_(dt), src_int = is_int(st), src_neg = 0;
    double v = 0, v2 = 0;
    u64 iv = 0, r = 0, old;
    const McFmt *sf = small_fmt(st), *df = small_fmt(dt);
    /* the source */
    if (src_int) {
        iv = sb < 64 ? a & ((1UL << sb) - 1) : a;
        if (is_sint(st) && sb < 64 && (iv >> (sb - 1) & 1))
            iv |= ~0UL << sb;
        src_neg = is_sint(st) && (s64)iv < 0;
    } else if (st == T_F32) {
        v = (double)mc_bitsf(ftz ? ftz32((u32)a) : (u32)a);
        v2 = (double)mc_bitsf(ftz ? ftz32((u32)b) : (u32)b);
    } else if (st == T_F64)
        v = mc_bitsd(a);
    else if (st == T_F16 || st == T_BF16)
        v = dec_any(st, (u32)a);
    else if (st == T_F16X2 || st == T_BF16X2) {
        v = dec_any(st == T_F16X2 ? T_F16 : T_BF16, (u32)a >> 16);
        v2 = dec_any(st == T_F16X2 ? T_F16 : T_BF16, (u32)a);
        two = 1;
    } else if (sf) {
        two = 1;
        if (st == T_E2M1X2) {
            v = mc_dec(sf, (u32)a >> 4 & 15);
            v2 = mc_dec(sf, (u32)a & 15);
        } else {
            v = mc_dec(sf, (u32)a >> 8 & 0xff);
            v2 = mc_dec(sf, (u32)a & 0xff);
        }
    } else if (st == T_UE8M0X2) {
        v = mc_dec_ue8m0((u32)a >> 8);
        v2 = mc_dec_ue8m0((u32)a);
        two = 1;
    } else
        return -1;
    /* the destination */
    if (is_int(dt)) {
        int dsg = is_sint(dt);
        if (two)
            return -1;
        if (src_int) {
            if (!sat)
                return -1; /* done without us */
            if (dsg) {
                s64 lo = db == 64 ? (s64)0x8000000000000000UL : -(1L << (db - 1)), hi = db == 64 ? 0x7fffffffffffffffL : (1L << (db - 1)) - 1;
                s64 x = (s64)iv;
                if (!is_sint(st) && iv > (u64)hi)
                    x = hi;
                else if (x < lo)
                    x = lo;
                else if (x > hi)
                    x = hi;
                r = (u64)x;
            } else {
                u64 hi = db == 64 ? ~0UL : (1UL << db) - 1;
                r = src_neg ? 0 : iv > hi ? hi : iv;
            }
        } else if (st == T_F32 || st == T_F64 || st == T_F16 || st == T_BF16) {
            if (!irnd)
                return -1;
            if (v != v) {
                /* The PTX manual has 0. The hardware (seen on sm_120) has 0 only from a float (or a half) to 32
                   bits or fewer, and otherwise the top bit of the type: -128 for .s8 and 128 for .u8 from a double. */
                if (db == 64 || st == T_F64)
                    r = dsg ? (u64)0 - (1UL << (db - 1)) : 1UL << (db - 1);
                else
                    r = 0;
            } else {
                v = mc_rint(v, rm);
                if (dsg) {
                    double lim = db == 64 ? 9223372036854775808.0 : (double)(1L << (db - 1));
                    r = v >= lim ? (db == 64 ? 0x7fffffffffffffffUL : (1UL << (db - 1)) - 1) : v < -lim ? (u64)0 - (db == 64 ? 1UL << 63 : 1UL << (db - 1)) : (u64)(s64)v;
                } else {
                    double lim = db == 64 ? 18446744073709551616.0 : (double)(1UL << db);
                    r = v <= 0 ? 0 : v >= lim ? (db == 64 ? ~0UL : (1UL << db) - 1) : v >= 9223372036854775808.0 ? (u64)(v - 9223372036854775808.0) + (1UL << 63) : (u64)v;
                }
            }
        } else
            return -1;
        if (db < 64)
            r &= (1UL << db) - 1;
        if (dsg && db < rb && (r >> (db - 1) & 1))
            r |= ~0UL << db;
        if (rb < 64)
            r &= (1UL << rb) - 1;
        *out = r;
        return 0;
    }
    if (dt == T_F32 || dt == T_F64) {
        Slot x;
        if (two || sf || st == T_UE8M0X2 || st == T_F16X2 || st == T_BF16X2)
            return -1;
        x.u = 0;
        if (src_int) {
            old = mc_round_begin(rm);
            if (dt == T_F32)
                x.f = is_sint(st) ? (float)(s64)iv : (float)iv;
            else
                x.d = is_sint(st) ? (double)(s64)iv : (double)iv;
            mc_setfpcr(old);
        } else {
            if (irnd)
                v = mc_rint(v, rm);
            if (sat)
                v = v != v ? 0.0 : v < 0 ? 0.0 : v > 1 ? 1.0 : v;
            if (dt == T_F32) {
                old = mc_round_begin(rm);
                x.f = (float)v;
                mc_setfpcr(old);
                if (ftz)
                    x.w = ftz32(x.w);
                if (irnd && v != v) /* as the device has it (math1's note) */
                    x.w = 0x7fffffffU;
            } else
                x.d = v;
        }
        *out = dt == T_F32 ? (u64)x.w : x.u;
        return 0;
    }
    if (src_int) { /* integers to the small formats go through a double */
        old = mc_round_begin(rm);
        v = is_sint(st) ? (double)(s64)iv : (double)iv;
        mc_setfpcr(old);
    }
    switch (dt) {
    case T_F16:
        if (two)
            return -1;
        *out = enc_half(&mc_fmt_f16, v, spec);
        return 0;
    case T_BF16:
        if (two)
            return -1;
        *out = enc_half(&mc_fmt_bf16, v, spec);
        return 0;
    case T_TF32:
        if (two || st != T_F32)
            return -1;
        *out = (u64)enc_half(&mc_fmt_tf32, v, spec) << 13;
        return 0;
    case T_F16X2:
    case T_BF16X2:
        if (!two)
            return -1;
        df = dt == T_F16X2 ? &mc_fmt_f16 : &mc_fmt_bf16;
        *out = (u64)enc_half(df, v, spec) << 16 | enc_half(df, v2, spec);
        return 0;
    case T_UE8M0X2:
        if (!two || (rm != MC_RZ && rm != MC_RP))
            return -1;
        *out = (u64)mc_enc_ue8m0(v, rm, satf) << 8 | mc_enc_ue8m0(v2, rm, satf);
        return 0;
    }
    if (df) {
        if (!two || !satf || (rm != MC_RN && rm != MC_RZ) || sf)
            return -1;
        if (dt == T_E2M1X2)
            *out = (u64)enc_half(df, v, spec) << 4 | enc_half(df, v2, spec);
        else
            *out = (u64)enc_half(df, v, spec) << 8 | enc_half(df, v2, spec);
        (void)relu;
        return 0;
    }
    return -1;
}

u64 mc_cvt(u32 spec, u64 a, u64 b, u64 c)
{
    u64 r = 0;
    (void)c;
    cvt_do(spec, a, b, &r);
    return r;
}

int mc_cvt_ok(u32 spec)
{
    u64 r;
    return cvt_do(spec, 0, 0, &r) == 0;
}

/* ---- floating point, the general case ---- */

static double sat01(double v) { return v != v ? 0.0 : v < 0 ? 0.0 : v > 1 ? 1.0 : v; }

static const double LN2 = 0.69314718055994530942;

static double log2_(double x)
{
    int e;
    double m;
    if (!(x > 0) || x != x || x > 1.7e308)
        return log(x) / LN2;
    m = frexp(x, &e);
    return (double)(e - 1) + log(m * 2) / LN2;
}

static double exp2_(double x)
{
    double fl;
    if (x != x)
        return x;
    if (x > 1100)
        return mc_bitsd(0x7ff0000000000000UL);
    if (x < -1100)
        return 0;
    fl = floor(x);
    return ldexp(exp((x - fl) * LN2), (int)fl);
}

static double tanh_(double x)
{
    double e;
    if (x != x)
        return x;
    if (x > 20)
        return 1;
    if (x < -20)
        return -1;
    if (x > -1e-4 && x < 1e-4)
        return x - x * x * x / 3;
    e = exp(2 * x);
    return (e - 1) / (e + 1);
}

static double minmax(int max, double a, double b, u32 flags)
{
    int xs = 0;
    double r;
    if (flags & FF_XORSIGN)
        xs = (int)((mc_dbits(a) ^ mc_dbits(b)) >> 63);
    if (flags & FF_ABS) {
        a = a < 0 ? -a : mc_bitsd(mc_dbits(a) & 0x7fffffffffffffffUL);
        b = b < 0 ? -b : mc_bitsd(mc_dbits(b) & 0x7fffffffffffffffUL);
    }
    if (a != a || b != b) {
        if ((flags & FF_NAN) || (a != a && b != b))
            return mc_bitsd(0x7ff8000000000000UL);
        return a != a ? b : a;
    }
    if (a < b)
        r = max ? b : a;
    else if (b < a)
        r = max ? a : b;
    else /* equal, or zeros of both signs: -0 is the smaller */
        r = mc_bitsd(max ? mc_dbits(a) & mc_dbits(b) : mc_dbits(a) | mc_dbits(b));
    if (flags & FF_XORSIGN)
        r = mc_bitsd((mc_dbits(r) & 0x7fffffffffffffffUL) | (u64)xs << 63);
    return r;
}

/* the operation on doubles; single is set when the result must be rounded as a float operation would */
static double fop(u32 sub, u32 flags, double a, double b, double c, int single)
{
    float fa = (float)a, fb = (float)b, fc = (float)c;
    switch (sub) {
    case FG_ADD:
        return single ? (double)(fa + fb) : a + b;
    case FG_SUB:
        return single ? (double)(fa - fb) : a - b;
    case FG_MUL:
        return single ? (double)(fa * fb) : a * b;
    case FG_DIV:
        return single ? (double)(fa / fb) : a / b;
    case FG_FMA:
        return single ? (double)mc_fmaf(fa, fb, fc) : mc_fma(a, b, c);
    case FG_MIN:
    case FG_MAX:
        a = minmax(sub == FG_MAX, a, b, flags);
        if (flags & FF_3SRC)
            a = minmax(sub == FG_MAX, a, (flags & FF_ABS) && c < 0 ? -c : c, flags & ~(u32)(FF_XORSIGN | FF_ABS));
        return a;
    case FG_ABS:
        return mc_bitsd(mc_dbits(a) & 0x7fffffffffffffffUL);
    case FG_NEG:
        return mc_bitsd(mc_dbits(a) ^ 0x8000000000000000UL);
    case FG_RCP:
        return single ? (double)(1.0f / fa) : 1.0 / a;
    case FG_SQRT:
        return single ? (double)mc_sqrtf(fa) : mc_sqrt(a);
    case FG_RSQRT:
        return 1.0 / mc_sqrt(a);
    case FG_SIN:
        return sin(a);
    case FG_COS:
        return cos(a);
    case FG_LG2:
        return log2_(a);
    case FG_EX2:
        return exp2_(a);
    case FG_TANH:
        return tanh_(a);
    case FG_COPYSIGN:
        return mc_bitsd((mc_dbits(b) & 0x7fffffffffffffffUL) | (mc_dbits(a) & 0x8000000000000000UL));
    }
    return 0;
}

static u32 half_op(u32 sub, u32 flags, const McFmt *f, int t, u32 a, u32 b, u32 c)
{
    double r = fop(sub, flags, dec_any(t, a), dec_any(t, b), dec_any(t, c), 0);
    if (flags & FF_SAT)
        r = sat01(r);
    return mc_enc(f, r, (int)(flags & FF_RMODE), 0);
}

u64 mc_fgen(u32 sub, u32 flags, Slot a, Slot b, Slot c)
{
    int t = (int)(flags >> FF_TYPE_SHIFT & 0xff), rm = (int)(flags & FF_RMODE);
    u64 old = 0;
    double r;
    Slot x;
    x.u = 0;
    switch (t) {
    case T_F32:
        if (flags & FF_FTZ) {
            a.w = ftz32(a.w);
            b.w = ftz32(b.w);
            c.w = ftz32(c.w);
        }
        if (rm != MC_RN)
            old = mc_round_begin(rm);
        r = fop(sub, flags, (double)a.f, (double)b.f, (double)c.f, 1);
        x.f = (float)r;
        if (rm != MC_RN)
            mc_setfpcr(old);
        if (flags & FF_SAT)
            x.f = (float)sat01((double)x.f);
        if (flags & FF_FTZ)
            x.w = ftz32(x.w);
        return x.w;
    case T_F64:
        if (rm != MC_RN)
            old = mc_round_begin(rm);
        x.d = fop(sub, flags, a.d, b.d, c.d, 0);
        if (rm != MC_RN)
            mc_setfpcr(old);
        if (flags & FF_SAT)
            x.d = sat01(x.d);
        return x.u;
    case T_F16:
        return half_op(sub, flags, &mc_fmt_f16, T_F16, a.w, b.w, c.w);
    case T_BF16:
        return half_op(sub, flags, &mc_fmt_bf16, T_BF16, a.w, b.w, c.w);
    case T_F16X2:
        return (u64)half_op(sub, flags, &mc_fmt_f16, T_F16, a.w >> 16, b.w >> 16, c.w >> 16) << 16 |
               half_op(sub, flags, &mc_fmt_f16, T_F16, a.w, b.w, c.w);
    case T_BF16X2:
        return (u64)half_op(sub, flags, &mc_fmt_bf16, T_BF16, a.w >> 16, b.w >> 16, c.w >> 16) << 16 |
               half_op(sub, flags, &mc_fmt_bf16, T_BF16, a.w, b.w, c.w);
    }
    return 0;
}

/* ---- atom, red ---- */

u64 mc_atom(Blk *b, u32 spec, u8 *p, u64 x, u64 y)
{
    u32 op = spec & 15, t = spec >> 4;
    int bits = mc_tbits((int)t), sg = t >= T_S8 && t <= T_S64;
    u64 old, nv;
    Slot o, v, r;
    (void)b;
    if (bits < 64)
        x &= (1UL << bits) - 1, y &= (1UL << bits) - 1;
    /* a word of 32 or 64 bits: read, the new value made, and written if the word is still what was read, else again
       (no lock: the stripe's mutex was most of a histogram's time, and its kernels did not run side by side).
       16 bits: under the address's lock, as before. */
    if (bits < 32)
        mcuda_lock_addr(p);
again:
    old = bits == 64 ? __atomic_load_n((u64 *)p, __ATOMIC_SEQ_CST) : bits == 32 ? __atomic_load_n((u32 *)p, __ATOMIC_SEQ_CST) : *(u16 *)p;
    o.u = old;
    v.u = x;
    r.u = 0;
    nv = old;
    switch (op) {
    case AT_AND:
        nv = old & x;
        break;
    case AT_OR:
        nv = old | x;
        break;
    case AT_XOR:
        nv = old ^ x;
        break;
    case AT_CAS:
        nv = old == x ? y : old;
        break;
    case AT_EXCH:
        nv = x;
        break;
    case AT_ADD:
        if (t == T_F32) {
            r.f = o.f + v.f;
            nv = r.w;
        } else if (t == T_F64) {
            r.d = o.d + v.d;
            nv = r.u;
        } else if (t == T_F16)
            nv = mc_enc(&mc_fmt_f16, (double)mc_h2f_tab[old & 0xffff] + (double)mc_h2f_tab[x & 0xffff], MC_RN, 0);
        else if (t == T_BF16)
            nv = mc_enc(&mc_fmt_bf16, (double)mc_bitsf((u32)old << 16) + (double)mc_bitsf((u32)x << 16), MC_RN, 0);
        else
            nv = old + x;
        break;
    case AT_INC:
        nv = old >= x ? 0 : old + 1;
        break;
    case AT_DEC:
        nv = (old == 0 || old > x) ? x : old - 1;
        break;
    case AT_MIN:
    case AT_MAX: {
        int less;
        if (t == T_F32)
            less = v.f < o.f;
        else if (t == T_F64)
            less = v.d < o.d;
        else if (sg)
            less = bits == 64 ? (s64)x < (s64)old : (s32)x < (s32)old;
        else
            less = x < old;
        if (op == AT_MIN)
            nv = less ? x : old;
        else {
            int more;
            if (t == T_F32)
                more = v.f > o.f;
            else if (t == T_F64)
                more = v.d > o.d;
            else if (sg)
                more = bits == 64 ? (s64)x > (s64)old : (s32)x > (s32)old;
            else
                more = x > old;
            nv = more ? x : old;
        }
        break;
    }
    }
    if (bits == 64) {
        u64 e = old;
        if (!__atomic_compare_exchange_n((u64 *)p, &e, nv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            goto again;
    } else if (bits == 32) {
        u32 e = (u32)old;
        if (!__atomic_compare_exchange_n((u32 *)p, &e, (u32)nv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            goto again;
    } else {
        *(u16 *)p = (u16)nv;
        mcuda_unlock_addr(p);
    }
    return old;
}

/* ---- warp-synchronous instructions ---- */

static double mma_dec(int ty, u32 e, int kind4)
{
    switch (ty) {
    case 0:
        return (double)mc_h2f_tab[e & 0xffff];
    case 1:
        return (double)mc_bitsf((e & 0xffff) << 16);
    case 2:
        return (double)mc_bitsf(e & ~0x1fffU);
    case 5:
        return mc_dec(&mc_fmt_e4m3, e & 0xff);
    case 6:
        return mc_dec(&mc_fmt_e5m2, e & 0xff);
    case 7:
        /* (in a byte it is bits 2 to 5; the hardware reads bits 0 to 5 as e2m3, the same if bits 0 and 1 are 0) */
        return kind4 ? mc_dec(&mc_fmt_e2m1, e & 15) : mc_dec(&mc_fmt_e2m3, e & 0x3f);
    case 8:
        return mc_dec(&mc_fmt_e2m3, e & 0x3f);
    case 9:
        return mc_dec(&mc_fmt_e3m2, e & 0x3f);
    }
    return 0;
}

static s32 mma_int(int ty, u32 e)
{
    switch (ty) {
    case 3:
        return (s32)(s8)e;
    case 4:
        return (s32)(e & 0xff);
    case 10:
        return (s32)((e & 15) ^ 8) - 8;
    }
    return (s32)(e & 15);
}

/* D = A B + C for the 16 x 8 x K product a warp holds in fragments. */
/* MCUDA_MMA=0: the sums of mma in plain C, to check mc_mma_rows against (and always where the matrix
   routines are not written: they are arm64 assembly, fp_linux.s, and x86-64 has fp_c.c) */
static int mma_scalar(void)
{
#if defined(__x86_64__)
    return 1;
#else
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("MCUDA_MMA");
        v = e && e[0] == '0';
    }
    return v;
#endif
}

/* MCUDA_MMA_HW=1: the sums of a floating-point mma as the hardware makes them (seen on sm_120; tests/cuda/
   mmahw.py has the model and tests/cuda/hw/mma.txt the device's words it was found from). The default adds
   in double precision and rounds once, which is closer to the true sum; the hardware cuts, and how it cuts
   is not the same on every generation of it. All the kinds that are not of integers are covered; a sum that
   has an infinity or a NaN among its terms is made as without the switch. */
static int mma_hw_v = -1;

static int mma_hw(void)
{
    if (mma_hw_v < 0) {
        const char *e = getenv("MCUDA_MMA_HW");
        mma_hw_v = e && e[0] == '1';
    }
    return mma_hw_v;
}

void mc_mma_hw(int on) { mma_hw_v = on != 0; }

/* the exponent of a number that is not zero, as the hardware has it: its field's, so not below min */
static int hw_exp(double v, int min)
{
    int e = (int)(mc_dbits(v) >> 52 & 0x7ff) - 1023;
    return e < min ? min : e;
}

static const s16 hw_emin[10] = {-14, -126, -126, 0, 0, -6, -14, 0, 0, -2};

/* c + the sum of a[k] * b[8 k], k < K, the hardware's way: every term cut toward zero to a multiple of
   2^(E - 25), E the largest exponent among them (a product's is the sum of its factors'), an exact sum, and
   that cut to .f32 or (half) rounded to .f16. ea, eb: the exponents, a large negative number for a zero. */
/* S 2^e cut toward zero to .f32; a zero is +0 */
static u32 hw_f32(s64 S, int e)
{
    u64 m = (u64)(S < 0 ? -S : S);
    double d;
    int n;
    if (S == 0)
        return 0;
    for (n = 0; m >> n > 0xffffff; n++)
        ;
    m = m >> n << n;
    d = (double)m * mc_bitsd((u64)(1023 + e) << 52);
    if (d >= mc_bitsd((u64)(1023 + 128) << 52))
        return S < 0 ? 0xff800000U : 0x7f800000U;
    if (d < mc_bitsd((u64)(1023 - 126) << 52)) { /* subnormal: cut at 2^-149 */
        m = (u64)(d * mc_bitsd((u64)(1023 + 149) << 52));
        return m ? (u32)m | (S < 0 ? 0x80000000U : 0) : 0;
    }
    return mc_fbits((float)d) | (S < 0 ? 0x80000000U : 0);
}

/* The same for kind::mxf4 and mxf4nvf4 (e2m1 in four bits, K = 64, each chunk of the K with a scale, here
   sc[] with exponents se[]), which the hardware does another way: the products are added sixteen at a time,
   exactly; each such sum times its scale is cut toward zero to a multiple of 2^(E - 35), and so is c; E is
   the largest of c's exponent and the exponents of the scales of the chunks with a product that is not 0. */
static u32 mma_hw_sum4(const double *a, const double *b, int K, int chunk, const int *se, double c)
{
    int k, g, E = -100000, n;
    s64 S = 0;
    double I[4], z;
    if (c != 0)
        E = hw_exp(c, -126);
    for (g = 0; g < K / 16; g++) {
        I[g] = 0;
        z = 0;
        for (k = g * 16; k < g * 16 + 16; k++) {
            double p = a[k] * b[8 * k];
            I[g] += p;
            z += p < 0 ? -p : p;
        }
        if (z != 0 && se[g * 16 / chunk] > E)
            E = se[g * 16 / chunk];
    }
    if (E < -50000)
        return 0;
    for (g = 0; g < K / 16; g++) {
        n = se[g * 16 / chunk] - E + 35;
        if (n > -900)
            S += (s64)(I[g] * mc_bitsd((u64)(1023 + n) << 52));
    }
    S += (s64)(c * mc_bitsd((u64)(1023 + 35 - E) << 52));
    return hw_f32(S, E - 35);
}

static u32 mma_hw_sum(const double *a, const int *ea, const double *b, const int *eb, int K, double c, int half)
{
    int k, E = -100000, e;
    s64 S = 0;
    u64 m;
    double sc, d;
    if (c != 0)
        E = hw_exp(c, half ? -14 : -126);
    for (k = 0; k < K; k++) {
        e = ea[k] + eb[8 * k];
        if (e > E)
            E = e;
    }
    if (E < -50000)
        return 0;
    sc = mc_bitsd((u64)(1023 + 25 - E) << 52);
    for (k = 0; k < K; k++)
        S += (s64)(a[k] * b[8 * k] * sc);
    S += (s64)(c * sc);
    if (S == 0)
        return 0;
    m = (u64)(S < 0 ? -S : S);
    if (half) {
        u32 r;
        d = (double)m * mc_bitsd((u64)(1023 + E - 25) << 52);
        r = mc_enc(&mc_fmt_f16, d, MC_RN, 0);
        return r & 0x7fff ? r | (S < 0 ? 0x8000U : 0) : 0;
    }
    return hw_f32(S, E - 25);
}

static int do_mma(Blk *b, Thr **grp)
{
    double Af[16 * 64], Bf[128 * 8]; /* (B: 128 rows for the sparse e2m1 products of K 128) */
    int Ea[16 * 64], Eb[128 * 8];
    s32 Ai[16 * 64], Bi[128 * 8];
    u32 out[32][4];
    Thr *t0 = grp[0];
    s32 *x;
    int K, ta, tb, acc, sat, bs, na, nb, nc, ebits, epr, lane, r, w, i, j, k, isint, kind4, hw, hwnf = 0, sp;
    u32 emask;
    for (lane = 0; lane < 32; lane++)
        if (!grp[lane]) {
            for (i = 0; i < 32 && !grp[i]; i++)
                ;
            mc_fault(b, i < 32 ? grp[i] : 0, "mma.sync needs all 32 threads of the warp%s", 0, 0);
            return -1;
        }
    x = t0->f->xtra + t0->ip->e;
    K = x[1];
    ta = x[2];
    tb = x[3];
    acc = x[4];
    sat = x[5] & 1;
    sp = x[5] >> 1 & 1;
    bs = x[6];
    na = x[7];
    nb = x[8];
    nc = x[9];
    isint = acc == 2;
    ebits = 32 * 32 * na / (16 * (sp ? K / 2 : K)); /* the 16 K elements of A lie in the na registers of 32 threads
                                                        (sparse: the K / 2 kept ones of each row) */
    kind4 = ebits == 4;
    epr = 32 / ebits;
    emask = ebits == 32 ? 0xffffffffU : (1U << ebits) - 1;
    hw = !isint && !sp && mma_hw(); /* (the sparse ones: plain sums) */
    if (!sp && !isint && !bs && acc == 0 && ebits == 16 && ta == 0 && tb == 0 && K == 16 && na == 4 && nb == 2 && nc == 4 &&
        !mma_scalar()) {
        /* m16n8k16 of f16 with sums in f32, by far the most frequent: the operands are laid out as matrices,
           and mc_mma_f16 does the rest. (Its sums round as the ones below do, because a product of two f16
           is exact in a double. If one of its results is a NaN it says so, and which NaN that is is left to
           the code below.) */
        u32 A16[128], C32[128];
        u16 B16[128];
        double W[640];
        Slot *Rs[32];
        int same = 1;
        for (lane = 0; lane < 32; lane++) {
            Rs[lane] = grp[lane]->R;
            same &= grp[lane]->ip == t0->ip;
        }
        x += 10;
        if (same)
            mc_mma_get16(Rs, x + 4, A16, B16, C32); /* what the loop below does */
        else
        for (lane = 0; lane < 32; lane++) {
            Thr *t = grp[lane];
            s32 *xs = t->f->xtra + t->ip->e + 10 + 4;
            Slot *R = t->R;
            int g = lane >> 2, tt = lane & 3;
            u32 *ap = &A16[g * 8 + tt], *cp = &C32[g * 8 + 2 * tt], reg;
            u16 *bp = &B16[tt * 16 + g];
            ap[0] = R[xs[0]].w;
            ap[64] = R[xs[1]].w;
            ap[4] = R[xs[2]].w;
            ap[68] = R[xs[3]].w;
            reg = R[xs[4]].w;
            bp[0] = (u16)reg;
            bp[8] = (u16)(reg >> 16);
            reg = R[xs[5]].w;
            bp[64] = (u16)reg;
            bp[72] = (u16)(reg >> 16);
            cp[0] = R[xs[6]].w;
            cp[1] = R[xs[7]].w;
            cp[64] = R[xs[8]].w;
            cp[65] = R[xs[9]].w;
        }
        if (!(hw ? mc_mma_f16hw(A16, B16, C32, W) : mc_mma_f16(A16, B16, C32, W))) {
            if (same)
                mc_mma_put(Rs, x, C32);
            else
            for (lane = 0; lane < 32; lane++) {
                Thr *t = grp[lane];
                s32 *xs = t->f->xtra + t->ip->e + 10;
                Slot *R = t->R;
                u32 *cp = &C32[(lane >> 2) * 8 + 2 * (lane & 3)];
                R[xs[0]].u = cp[0];
                R[xs[1]].u = cp[1];
                R[xs[2]].u = cp[64];
                R[xs[3]].u = cp[65];
            }
            return 0;
        }
        x -= 10;
    }
    if (!sp && isint && !sat && (ta == 3 || ta == 4) && (tb == 3 || tb == 4) && K == 32 && na == 4 && nb == 2 && nc == 4 &&
        !mma_scalar()) {
        /* m16n8k32 of bytes with sums in s32 that wrap: the same way, by mc_mma_s8 */
        u32 A8[128], C32[128];
        u8 B8[256];
        double W[384];
        Slot *Rs[32];
        int same = 1;
        for (lane = 0; lane < 32; lane++) {
            Rs[lane] = grp[lane]->R;
            same &= grp[lane]->ip == t0->ip;
        }
        x += 10;
        if (same)
            mc_mma_get8(Rs, x + 4, A8, B8, C32);
        else
        for (lane = 0; lane < 32; lane++) {
            Thr *t = grp[lane];
            s32 *xs = t->f->xtra + t->ip->e + 10 + 4;
            Slot *R = t->R;
            int g = lane >> 2, tt = lane & 3;
            u32 *ap = &A8[g * 8 + tt], *cp = &C32[g * 8 + 2 * tt], reg;
            u8 *bp = &B8[tt * 32 + g];
            ap[0] = R[xs[0]].w;
            ap[64] = R[xs[1]].w;
            ap[4] = R[xs[2]].w;
            ap[68] = R[xs[3]].w;
            reg = R[xs[4]].w;
            bp[0] = (u8)reg;
            bp[8] = (u8)(reg >> 8);
            bp[16] = (u8)(reg >> 16);
            bp[24] = (u8)(reg >> 24);
            reg = R[xs[5]].w;
            bp[128] = (u8)reg;
            bp[136] = (u8)(reg >> 8);
            bp[144] = (u8)(reg >> 16);
            bp[152] = (u8)(reg >> 24);
            cp[0] = R[xs[6]].w;
            cp[1] = R[xs[7]].w;
            cp[64] = R[xs[8]].w;
            cp[65] = R[xs[9]].w;
        }
        mc_mma_s8(A8, B8, C32, W, (long)((ta == 4) | (tb == 4) << 1));
        if (same)
            mc_mma_put(Rs, x, C32);
        else
        for (lane = 0; lane < 32; lane++) {
            Thr *t = grp[lane];
            s32 *xs = t->f->xtra + t->ip->e + 10;
            Slot *R = t->R;
            u32 *cp = &C32[(lane >> 2) * 8 + 2 * (lane & 3)];
            R[xs[0]].u = cp[0];
            R[xs[1]].u = cp[1];
            R[xs[2]].u = cp[64];
            R[xs[3]].u = cp[65];
        }
        return 0;
    }
    if (!isint && ebits == 16 && ta == 0 && tb == 0) {
        /* f16 operands, the usual ones: the same placement as below, without a call for every element */
        for (lane = 0; lane < 32; lane++) {
            Thr *t = grp[lane];
            s32 *xs = t->f->xtra + t->ip->e + 10 + nc;
            Slot *R = t->R;
            int g = lane >> 2, tt = lane & 3;
            for (r = 0; r < na; r++) {
                u32 reg = R[xs[r]].w;
                double *ap = &Af[(g + 8 * (r & 1)) * 64 + 2 * tt + 8 * (r >> 1)];
                ap[0] = (double)mc_h2f_tab[reg & 0xffff];
                ap[1] = (double)mc_h2f_tab[reg >> 16];
            }
            xs += na;
            for (r = 0; r < nb; r++) {
                u32 reg = R[xs[r]].w;
                int row = 2 * tt + 8 * r;
                Bf[row * 8 + g] = (double)mc_h2f_tab[reg & 0xffff];
                Bf[(row + 1) * 8 + g] = (double)mc_h2f_tab[reg >> 16];
            }
        }
    } else
    for (lane = 0; lane < 32; lane++) {
        Thr *t = grp[lane];
        s32 *xs = t->f->xtra + t->ip->e + 10 + nc;
        int g = lane >> 2, tt = lane & 3;
        for (r = 0; r < na; r++) {
            u32 reg = t->R[xs[r]].w;
            for (w = 0; w < epr; w++) {
                u32 e = reg >> (ebits * w) & emask;
                int row = g + 8 * (r & 1), col = epr * tt + w + 4 * epr * (r >> 1);
                if (isint)
                    Ai[row * 64 + col] = mma_int(ta, e);
                else
                    Af[row * 64 + col] = mma_dec(ta, e, kind4);
            }
        }
        xs += na;
        for (r = 0; r < nb; r++) {
            u32 reg = t->R[xs[r]].w;
            for (w = 0; w < epr; w++) {
                u32 e = reg >> (ebits * w) & emask;
                int row = epr * tt + w + 4 * epr * r;
                if (isint)
                    Bi[row * 8 + g] = mma_int(tb, e);
                else
                    Bf[row * 8 + g] = mma_dec(tb, e, kind4);
            }
        }
    }
    if (!sp && !isint && !bs && acc == 0 && nc == 4 && !mma_scalar() && !hw) {
        /* f32 sums, the usual case: all 128 of them by mc_mma_rows. It adds each product to its sum in one
           step, which rounds as multiplying and then adding does, because the products of these formats are
           exact in a double. */
        double S[16 * 8];
        for (lane = 0; lane < 32; lane++) {
            Thr *t = grp[lane];
            s32 *xs = t->f->xtra + t->ip->e + 10 + nc + na + nb;
            Slot *R = t->R;
            double *sp = &S[(lane >> 2) * 8 + 2 * (lane & 3)];
            sp[0] = (double)R[xs[0]].f;
            sp[1] = (double)R[xs[1]].f;
            sp[64] = (double)R[xs[2]].f;
            sp[65] = (double)R[xs[3]].f;
        }
        mc_mma_rows(Af, Bf, S, (long)K);
        /* (which NaN a sum of several becomes is left to the code below) */
        for (i = 0, j = 0; i < 128; i++)
            j |= S[i] != S[i];
        if (!j) {
        for (lane = 0; lane < 32; lane++) {
            Thr *t = grp[lane];
            s32 *xs = t->f->xtra + t->ip->e + 10;
            Slot *R = t->R;
            double *sp = &S[(lane >> 2) * 8 + 2 * (lane & 3)];
            Slot v;
            /* (a zero is +0 on the hardware, whatever the signs) */
            v.f = (float)sp[0];
            R[xs[0]].u = v.w == 0x80000000U ? 0 : v.w;
            v.f = (float)sp[1];
            R[xs[1]].u = v.w == 0x80000000U ? 0 : v.w;
            v.f = (float)sp[64];
            R[xs[2]].u = v.w == 0x80000000U ? 0 : v.w;
            v.f = (float)sp[65];
            R[xs[3]].u = v.w == 0x80000000U ? 0 : v.w;
        }
        return 0;
        }
    }
    if (hw) {
        /* the exponents, and whether all of A and B is finite (1024 is the exponent of what is not) */
        for (i = 0; i < 16; i++)
            for (k = 0; k < K; k++) {
                double v = Af[i * 64 + k];
                r = v != 0 ? hw_exp(v, hw_emin[ta]) : -200000;
                Ea[i * 64 + k] = r;
                hwnf |= r == 1024;
            }
        for (k = 0; k < K * 8; k++) {
            r = Bf[k] != 0 ? hw_exp(Bf[k], hw_emin[tb]) : -200000;
            Eb[k] = r;
            hwnf |= r == 1024;
        }
    }
    /* Row by row; the eight columns of a row advance together, each sum in the order of k, so that the host
       works on eight independent chains of additions. */
    for (i = 0; i < 16; i++) {
        if (isint) {
            s64 sl[8];
            u32 su[8];
            for (j = 0; j < 8; j++) {
                Thr *t = grp[(i & 7) * 4 + (j >> 1)];
                s32 *xs = t->f->xtra + t->ip->e + 10 + nc + na + nb;
                su[j] = t->R[xs[(i >> 3) * 2 + (j & 1)]].w;
                sl[j] = (s32)su[j];
            }
            if (sat) {
                for (k = 0; k < K; k++) {
                    s64 a = Ai[i * 64 + k];
                    const s32 *bp = &Bi[k * 8];
                    for (j = 0; j < 8; j++)
                        sl[j] += a * bp[j];
                }
                for (j = 0; j < 8; j++)
                    su[j] = (u32)(sl[j] > 2147483647L ? 2147483647L : sl[j] < -2147483648L ? -2147483648L : sl[j]);
            } else
                for (k = 0; k < K; k++) {
                    s32 a = Ai[i * 64 + k];
                    const s32 *bp = &Bi[k * 8];
                    for (j = 0; j < 8; j++)
                        su[j] += (u32)(a * bp[j]);
                }
            for (j = 0; j < 8; j++)
                out[(i & 7) * 4 + (j >> 1)][(i >> 3) * 2 + (j & 1)] = su[j];
        } else {
            double sd[8];
            int hwdone = 0;
            for (j = 0; j < 8; j++) {
                Thr *t = grp[(i & 7) * 4 + (j >> 1)];
                s32 *xs = t->f->xtra + t->ip->e + 10 + nc + na + nb;
                if (acc == 1)
                    sd[j] = (double)mc_h2f_tab[t->R[xs[i >> 3]].w >> (16 * (j & 1)) & 0xffff];
                else
                    sd[j] = (double)t->R[xs[(i >> 3) * 2 + (j & 1)]].f;
            }
            if (sp) {
                /* The sparse products: column k of A's compressed row is the dense column km[k], from the
                   metadata, a nibble a group of 4 (e2m1: of 8, pairs kept) with the two 2-bit indices of what
                   is kept, the lower one low. Its place (found on an RTX 5060 Ti): 16-bit kinds, row i, group q,
                   the thread 4 (i mod 8) + the selector (K 16) or 4 (i mod 8) + 2 selector + q / 4 (K 32),
                   nibble q mod 4 + 4 (i / 8); 8-bit and 4-bit floats, thread 4 (i mod 8) + i / 8 + 2 (q / 8),
                   nibble q mod 8. */
                const s32 *sx = t0->f->xtra + t0->ip->e + 10 + 2 * nc + na + nb, *xm = sx + (bs ? 6 : 0);
                int km[64], q, h, c, gw = kind4 ? 8 : 4, chunk = bs ? K / bs : K;
                u32 ra = 0;
                for (q = 0; q < K / gw; q++) {
                    int ln = ebits == 16 ? (i & 7) * 4 + (K == 16 ? xm[1] : 2 * xm[1] + (q >> 2)) : (i & 7) * 4 + (i >> 3) + 2 * (q >> 3);
                    int sh = ebits == 16 ? 4 * ((q & 3) + 4 * (i >> 3)) : 4 * (q & 7);
                    Thr *lm = grp[ln & 31];
                    u32 nib = lm->R[(lm->f->xtra + lm->ip->e + 10 + 2 * nc + na + nb + (bs ? 6 : 0))[0]].w >> sh & 15;
                    for (h = 0; h < 2; h++) {
                        int ix = h ? (int)(nib >> 2) : (int)(nib & 3);
                        if (kind4) {
                            km[4 * q + 2 * h] = 8 * q + 2 * ix;
                            km[4 * q + 2 * h + 1] = 8 * q + 2 * ix + 1;
                        } else
                            km[2 * q + h] = 4 * q + ix;
                    }
                }
                if (bs) {
                    Thr *la = grp[(i & 7) * 4 + 2 * (sx[2] & 1) + (i >> 3)];
                    ra = la->R[(la->f->xtra + la->ip->e + 10 + 2 * nc + na + nb)[0]].w;
                }
                for (c = 0; c < (bs ? bs : 1); c++) {
                    double ps[8];
                    for (j = 0; j < 8; j++)
                        ps[j] = bs ? 0 : sd[j];
                    for (k = 0; k < K / 2; k++)
                        if (km[k] / chunk == c) {
                            double a = Af[i * 64 + k];
                            const double *bp = &Bf[km[k] * 8];
                            for (j = 0; j < 8; j++)
                                ps[j] += a * bp[j];
                        }
                    for (j = 0; j < 8; j++)
                        if (bs) {
                            Thr *lb = grp[j * 4 + (sx[5] & 3)];
                            u32 rbv = lb->R[(lb->f->xtra + lb->ip->e + 10 + 2 * nc + na + nb)[3]].w;
                            sd[j] += ps[j] * mc_dec_ue8m0(ra >> (8 * ((sx[1] + c) & 3))) * mc_dec_ue8m0(rbv >> (8 * ((sx[4] + c) & 3)));
                        } else
                            sd[j] = ps[j];
                }
            } else if (hw && !bs) {
                /* an infinity or a NaN among the terms: the sum says which of the two comes out */
                for (j = 0; j < 8; j++) {
                    double c = sd[j], s = c;
                    if (hwnf || c - c != 0)
                        for (k = 0; k < K; k++)
                            s += Af[i * 64 + k] * Bf[k * 8 + j];
                    if (s - s != 0)
                        sd[j] = s;
                    else {
                        u32 rr = mma_hw_sum(&Af[i * 64], &Ea[i * 64], &Bf[j], &Eb[j], K, c, acc == 1);
                        out[(i & 7) * 4 + (j >> 1)][(i >> 3) * 2 + (j & 1)] = rr;
                        sd[j] = 0;
                        hwdone |= 1 << j;
                    }
                }
            } else if (bs) {
                /* scale_A[i][c] is byte (byte-id-a + c) of the scale register of the thread-id-a pair of quad i mod 8:
                   its first thread for rows 0..7, its second for rows 8..15; scale_B[c][j] is byte (byte-id-b + c) of
                   thread thread-id-b of quad j */
                s32 *sx = t0->f->xtra + t0->ip->e + 10 + 2 * nc + na + nb;
                int chunk = K / bs, c, se[4][8];
                double cd[8];
                Thr *la = grp[(i & 7) * 4 + 2 * (sx[2] & 1) + (i >> 3)];
                u32 ra = la->R[(la->f->xtra + la->ip->e + 10 + 2 * nc + na + nb)[0]].w;
                for (j = 0; j < 8; j++)
                    cd[j] = sd[j];
                for (c = 0; c < bs; c++) {
                    double ps[8], sa = mc_dec_ue8m0(ra >> (8 * ((sx[1] + c) & 3)));
                    for (j = 0; j < 8; j++)
                        ps[j] = 0;
                    for (k = c * chunk; k < (c + 1) * chunk; k++) {
                        double a = Af[i * 64 + k];
                        const double *bp = &Bf[k * 8];
                        for (j = 0; j < 8; j++)
                            ps[j] += a * bp[j];
                    }
                    for (j = 0; j < 8; j++) {
                        Thr *lb = grp[j * 4 + (sx[5] & 3)];
                        u32 rbv = lb->R[(lb->f->xtra + lb->ip->e + 10 + 2 * nc + na + nb)[3]].w;
                        double sv = sa * mc_dec_ue8m0(rbv >> (8 * ((sx[4] + c) & 3)));
                        sd[j] += ps[j] * sv;
                        se[c][j] = (int)(mc_dbits(sv) >> 52 & 0x7ff) - 1023;
                    }
                }
                if (hw)
                    for (j = 0; j < 8; j++) {
                        u32 rr;
                        if (sd[j] - sd[j] != 0)
                            continue;
                        if (kind4 && acc == 0) {
                            int sej[4];
                            for (c = 0; c < bs; c++)
                                sej[c] = se[c][j];
                            rr = mma_hw_sum4(&Af[i * 64], &Bf[j], K, chunk, sej, cd[j]);
                        } else {
                            /* the others as the kinds without scales, a product's exponent with its scale's */
                            double a2[64];
                            int e2[64];
                            for (k = 0; k < K; k++) {
                                a2[k] = Af[i * 64 + k] * mc_bitsd((u64)(1023 + se[k / chunk][j]) << 52);
                                e2[k] = Ea[i * 64 + k] + se[k / chunk][j];
                            }
                            rr = mma_hw_sum(a2, e2, &Bf[j], &Eb[j], K, cd[j], acc == 1);
                        }
                        out[(i & 7) * 4 + (j >> 1)][(i >> 3) * 2 + (j & 1)] = rr;
                        hwdone |= 1 << j;
                    }
            } else {
                /* the eight sums in variables of their own: the common case, and the one the time goes to */
                double s0 = sd[0], s1 = sd[1], s2 = sd[2], s3 = sd[3], s4 = sd[4], s5 = sd[5], s6 = sd[6], s7 = sd[7];
                const double *ap = &Af[i * 64], *bp = Bf;
                for (k = 0; k < K; k++, bp += 8) {
                    double a = ap[k];
                    s0 += a * bp[0];
                    s1 += a * bp[1];
                    s2 += a * bp[2];
                    s3 += a * bp[3];
                    s4 += a * bp[4];
                    s5 += a * bp[5];
                    s6 += a * bp[6];
                    s7 += a * bp[7];
                }
                sd[0] = s0;
                sd[1] = s1;
                sd[2] = s2;
                sd[3] = s3;
                sd[4] = s4;
                sd[5] = s5;
                sd[6] = s6;
                sd[7] = s7;
            }
            /* What is not a number is 0x7fffffff (0x7fff) and a zero is +0: so the hardware, for the kinds that
               are not block-scaled (those were not looked at). */
            for (j = 0; j < 8; j++) {
                u32 rr;
                if (hwdone >> j & 1)
                    continue;
                if (acc == 1) {
                    rr = mc_enc(&mc_fmt_f16, sd[j], MC_RN, 0);
                    if (!bs)
                        rr = sd[j] != sd[j] ? 0x7fff : rr == 0x8000 ? 0 : rr;
                } else {
                    rr = mc_fbits((float)sd[j]);
                    if (!bs)
                        rr = sd[j] != sd[j] ? 0x7fffffffU : rr == 0x80000000U ? 0 : rr;
                }
                out[(i & 7) * 4 + (j >> 1)][(i >> 3) * 2 + (j & 1)] = rr;
            }
        }
    }
    for (lane = 0; lane < 32; lane++) {
        Thr *t = grp[lane];
        s32 *xs = t->f->xtra + t->ip->e + 10;
        if (acc == 1) {
            t->R[xs[0]].u = out[lane][0] | out[lane][1] << 16;
            t->R[xs[1]].u = out[lane][2] | out[lane][3] << 16;
        } else
            for (r = 0; r < nc; r++)
                t->R[xs[r]].u = out[lane][r];
    }
    return 0;
}

static int do_ldmatrix(Blk *b, Thr **grp)
{
    u64 addr[32];
    u32 out[32][4];
    int lane, m, num, trans, shared, i;
    Thr *t0 = 0;
    for (lane = 0; lane < 32; lane++)
        if (grp[lane] && !t0)
            t0 = grp[lane];
    num = t0->f->xtra[t0->ip->e + 1] & 15;
    trans = t0->f->xtra[t0->ip->e + 1] >> 4 & 1;
    shared = t0->f->xtra[t0->ip->e + 1] >> 8 & 1;
    for (lane = 0; lane < 8 * num; lane++) {
        Thr *t = grp[lane];
        u64 ea;
        if (!t) {
            mc_fault(b, t0, "ldmatrix.sync: a thread that has to give a row address is not there%s (lane %lu)", 0, (u64)lane);
            return -1;
        }
        ea = t->R[t->ip->a].u + (u64)(s64)t->ip->c;
        if (shared)
            ea &= 0xffffffffUL; /* (an address in shared memory has 32 bits on the device: it wraps) */
        if (ea < b->shared_size || shared) {
            /* a row is 16 bytes */
            if (ea + 16 > b->shared_size) {
                mc_fault(b, t, "ldmatrix.sync%s: the row at 0x%lx is not inside the shared memory", 0, ea);
                return -1;
            }
            ea += (u64)b->shared;
        }
        if (ea < 4096) {
            mc_fault(b, t, "ldmatrix.sync%s: bad row address 0x%lx", 0, ea);
            return -1;
        }
        addr[lane] = ea;
    }
    for (lane = 0; lane < 32; lane++)
        for (m = 0; m < num; m++) {
            u32 v = 0;
            for (i = 0; i < 2; i++) {
                int row = trans ? 2 * (lane & 3) + i : lane >> 2, col = trans ? lane >> 2 : 2 * (lane & 3) + i;
                v |= (u32) * (u16 *)(addr[m * 8 + row] + 2 * (u64)col) << (16 * i);
            }
            out[lane][m] = v;
        }
    for (lane = 0; lane < 32; lane++)
        if (grp[lane]) {
            Thr *t = grp[lane];
            s32 *xs = t->f->xtra + t->ip->e + 2;
            for (m = 0; m < num; m++)
                t->R[xs[m]].u = out[lane][m];
        }
    return 0;
}

static int wsync_body(Blk *b, u32 warp, Thr **grp, u32 mask, u32 n)
{
    Thr *t0 = 0;
    u32 kind, lane, j, in[32], out[32], pv[32];
    u64 in64[32];
    (void)warp;
    (void)n;
    for (lane = 0; lane < 32; lane++)
        if (grp[lane]) {
            t0 = grp[lane];
            break;
        }
    if (!t0)
        return 0;
    kind = t0->ip->aux;
    switch (kind) {
    case WS_BARWARP:
        return 0;
    case WS_ACTIVEMASK:
        for (lane = 0; lane < 32; lane++)
            if (grp[lane])
                grp[lane]->R[grp[lane]->ip->d].u = mask;
        return 0;
    case WS_MMA:
        return do_mma(b, grp);
    case WS_LDMATRIX:
        return do_ldmatrix(b, grp);
    case WS_SHFL_UP:
    case WS_SHFL_DOWN:
    case WS_SHFL_BFLY:
    case WS_SHFL_IDX:
        for (lane = 0; lane < 32; lane++)
            in[lane] = grp[lane] ? grp[lane]->R[grp[lane]->ip->a].w : 0;
        for (lane = 0; lane < 32; lane++) {
            Thr *t = grp[lane];
            s32 src, maxl, minl;
            u32 bv, cv, seg;
            int ok;
            if (!t)
                continue;
            bv = t->R[t->ip->b].w & 31;
            cv = t->R[t->ip->c].w & 31;
            seg = t->R[t->ip->c].w >> 8 & 31;
            maxl = (s32)((lane & seg) | (cv & ~seg));
            minl = (s32)(lane & seg);
            switch (kind) {
            case WS_SHFL_UP:
                src = (s32)lane - (s32)bv;
                ok = src >= maxl;
                break;
            case WS_SHFL_DOWN:
                src = (s32)(lane + bv);
                ok = src <= maxl;
                break;
            case WS_SHFL_BFLY:
                src = (s32)(lane ^ bv);
                ok = src <= maxl;
                break;
            default:
                src = minl | (s32)(bv & ~seg);
                ok = src <= maxl;
                break;
            }
            if (!ok)
                src = (s32)lane;
            out[lane] = in[src & 31];
            pv[lane] = (u32)ok;
        }
        for (lane = 0; lane < 32; lane++)
            if (grp[lane]) {
                Thr *t = grp[lane];
                s32 pd = t->f->xtra[t->ip->e + 1];
                t->R[t->ip->d].u = out[lane];
                if (pd != NOSLOT)
                    t->R[pd].u = pv[lane];
            }
        return 0;
    case WS_VOTE_ALL:
    case WS_VOTE_ANY:
    case WS_VOTE_EQ:
    case WS_VOTE_BALLOT: {
        u32 ballot = 0, r;
        for (lane = 0; lane < 32; lane++)
            if (grp[lane] && (grp[lane]->R[grp[lane]->ip->a].w & 1))
                ballot |= 1U << lane;
        r = kind == WS_VOTE_BALLOT ? ballot : kind == WS_VOTE_ALL ? ballot == mask : kind == WS_VOTE_ANY ? ballot != 0 : (ballot == 0 || ballot == mask);
        for (lane = 0; lane < 32; lane++)
            if (grp[lane])
                grp[lane]->R[grp[lane]->ip->d].u = r;
        return 0;
    }
    case WS_MATCH_ANY32:
    case WS_MATCH_ANY64:
    case WS_MATCH_ALL32:
    case WS_MATCH_ALL64: {
        int wide = kind == WS_MATCH_ANY64 || kind == WS_MATCH_ALL64, all = 1;
        u64 first = 0;
        int have = 0;
        for (lane = 0; lane < 32; lane++)
            if (grp[lane]) {
                in64[lane] = wide ? grp[lane]->R[grp[lane]->ip->a].u : grp[lane]->R[grp[lane]->ip->a].w;
                if (!have)
                    first = in64[lane], have = 1;
                else if (in64[lane] != first)
                    all = 0;
            }
        for (lane = 0; lane < 32; lane++) {
            Thr *t = grp[lane];
            s32 pd;
            u32 r = 0;
            if (!t)
                continue;
            pd = t->f->xtra[t->ip->e + 1];
            if (kind == WS_MATCH_ANY32 || kind == WS_MATCH_ANY64) {
                for (j = 0; j < 32; j++)
                    if (grp[j] && in64[j] == in64[lane])
                        r |= 1U << j;
            } else {
                r = all ? mask : 0;
                if (pd != NOSLOT)
                    out[lane] = (u32)all;
            }
            pv[lane] = r;
        }
        for (lane = 0; lane < 32; lane++)
            if (grp[lane]) {
                Thr *t = grp[lane];
                s32 pd = t->f->xtra[t->ip->e + 1];
                t->R[t->ip->d].u = pv[lane];
                if (pd != NOSLOT && (kind == WS_MATCH_ALL32 || kind == WS_MATCH_ALL64))
                    t->R[pd].u = out[lane];
            }
        return 0;
    }
    case WS_REDUX: {
        s32 *x = t0->f->xtra + t0->ip->e;
        u32 op = (u32)x[1] & 15, fl = (u32)x[1], r = 0;
        int ty = x[2], have = 0;
        double fr = 0;
        for (lane = 0; lane < 32; lane++) {
            Thr *t = grp[lane];
            u32 v;
            if (!t)
                continue;
            v = t->R[t->ip->a].w;
            if (ty == T_F32) {
                double d = (double)mc_bitsf(v);
                if (!have)
                    fr = (fl & 16) ? (d < 0 ? -d : mc_bitsd(mc_dbits(d) & 0x7fffffffffffffffUL)) : d;
                else
                    fr = minmax(op == 2, fr, d, ((fl & 16) ? FF_ABS : 0) | ((fl & 32) ? FF_NAN : 0));
            } else if (!have)
                r = v;
            else
                switch (op) {
                case 0:
                    r += v;
                    break;
                case 1:
                    r = ty == T_S32 ? ((s32)v < (s32)r ? v : r) : (v < r ? v : r);
                    break;
                case 2:
                    r = ty == T_S32 ? ((s32)v > (s32)r ? v : r) : (v > r ? v : r);
                    break;
                case 3:
                    r &= v;
                    break;
                case 4:
                    r |= v;
                    break;
                default:
                    r ^= v;
                    break;
                }
            have = 1;
        }
        if (ty == T_F32)
            r = mc_fbits((float)fr);
        for (lane = 0; lane < 32; lane++)
            if (grp[lane])
                grp[lane]->R[grp[lane]->ip->d].u = r;
        return 0;
    }
    }
    mc_fault(b, t0, "internal error: unknown warp instruction%s %lu", 0, kind);
    return -1;
}

int mc_stats_on;

int mc_wsync(Blk *b, u32 warp, Thr **grp, u32 mask, u32 n)
{
    u64 t0;
    int r;
    if (!mc_stats_on)
        return wsync_body(b, warp, grp, mask, n);
    /* (the processor's counter: asking the system for the time twice would take longer than the operation) */
    t0 = mc_ticks();
    r = wsync_body(b, warp, grp, mask, n);
    b->wsync_n++;
    b->wsync_usec += mc_ticks() - t0;
    return r;
}

/* ---- functions that a module may declare .extern and call ---- */

static const double PI = 3.14159265358979323846;

static double erf_(double x)
{
    double ax = x < 0 ? -x : x, s, term, r;
    int n;
    if (x != x)
        return x;
    if (ax < 2.5) {
        s = term = ax;
        for (n = 1; n < 80; n++) {
            term *= -ax * ax / n;
            s += term / (2 * n + 1);
            if ((term < 0 ? -term : term) < 1e-18 * s)
                break;
        }
        r = s * 1.1283791670955125739;
    } else if (ax > 6)
        r = 1;
    else { /* 1 - erfc by its continued fraction */
        double f = 0;
        for (n = 60; n >= 1; n--)
            f = n * 0.5 / (ax + f);
        r = 1 - exp(-ax * ax) / ((ax + f) * 1.7724538509055160273);
    }
    return x < 0 ? -r : r;
}

/* The gamma function (Lanczos, g = 7): good to some 1e-14 relative, which is more than a float needs. */
static double lanczos(double x)
{
    static const double c[9] = {0.99999999999980993, 676.5203681218851, -1259.1392167224028, 771.32342877765313,
                                -176.61502916214059, 12.507343278686905, -0.13857109526572012,
                                9.9843695780195716e-6, 1.5056327351493116e-7};
    double a = c[0];
    int i;
    for (i = 1; i < 9; i++)
        a += c[i] / (x + (double)i - 1);
    return a;
}

static double tgamma_(double x)
{
    static const double pi = 3.14159265358979323846;
    double t;
    if (x != x)
        return x;
    if (x == mc_rintm(x)) {
        if (x <= 0)
            return x == 0 ? 1 / x : (x - x) / (x - x);
        if (x <= 23) {
            double f = 1;
            int i;
            for (i = 2; i < (int)x; i++)
                f *= i;
            return f;
        }
    }
    if (x < 0.5)
        return pi / (sin(pi * x) * tgamma_(1 - x));
    if (x > 172)
        return 1 / mc_bitsd(0);
    t = x + 6.5;
    return 2.5066282746310002 * pow(t, x - 0.5) * exp(-t) * lanczos(x);
}

static double lgamma_(double x)
{
    static const double pi = 3.14159265358979323846;
    double t, s;
    if (x != x)
        return x;
    if (x - x != 0)
        return 1 / mc_bitsd(0);
    if (x <= 0 && x == mc_rintm(x))
        return 1 / mc_bitsd(0);
    if (x == 1 || x == 2)
        return 0;
    if (x < 0.5) {
        s = sin(pi * x);
        return log(pi / (s < 0 ? -s : s)) - lgamma_(1 - x);
    }
    t = x + 6.5;
    return 0.91893853320467274 + (x - 0.5) * log(t) - t + log(lanczos(x));
}

static double erfc_(double x)
{
    double f = 0;
    int n;
    if (x < 2.5)
        return 1 - erf_(x);
    if (x > 27)
        return 0;
    for (n = 60; n >= 1; n--)
        f = n * 0.5 / (x + f);
    return exp(-x * x) / ((x + f) * 1.7724538509055160273);
}

static double log1p_(double x)
{
    double u = 1 + x;
    if (u == 1)
        return x;
    return log(u) * x / (u - 1);
}

static double expm1_(double x)
{
    double u;
    if (x > -1e-5 && x < 1e-5)
        return x + x * x / 2;
    u = exp(x);
    if (u == 1)
        return x;
    if (u - 1 == -1)
        return -1;
    return (u - 1) * x / log(u);
}

static double cbrt_(double x)
{
    double a = x < 0 ? -x : x, y;
    int i;
    if (a == 0 || a != a || a > 1.7e308)
        return x;
    y = exp(log(a) / 3);
    for (i = 0; i < 2; i++)
        y = y - (y * y * y - a) / (3 * y * y);
    return x < 0 ? -y : y;
}

static double hypot_(double x, double y)
{
    double a = x < 0 ? -x : x, c = y < 0 ? -y : y, t;
    if (a < c) {
        t = a;
        a = c;
        c = t;
    }
    if (a == 0 || a > 1.7e308)
        return a;
    if (c != c)
        return c;
    t = c / a;
    return a * mc_sqrt(1 + t * t);
}

static double sinpi_(double x)
{
    double r = x - 2 * floor(x / 2); /* [0, 2) */
    if (r == 0 || r == 1)
        return x < 0 ? -0.0 : 0.0;
    return r < 0.5 ? sin(PI * r) : r < 1.5 ? sin(PI * (1 - r)) : sin(PI * (r - 2));
}

static double remainder_(double x, double y)
{
    double q;
    if (y == 0 || x != x || y != y)
        return mc_bitsd(0x7ff8000000000000UL);
    q = mc_rintn(x / y);
    return mc_fma(-q, y, x);
}

enum {
    BF_SIN, BF_COS, BF_TAN, BF_ASIN, BF_ACOS, BF_ATAN, BF_SINH, BF_COSH, BF_TANH, BF_EXP, BF_EXP2, BF_EXP10, BF_EXPM1, BF_LOG,
    BF_LOG2, BF_LOG10, BF_LOG1P, BF_SQRT, BF_RSQRT, BF_CBRT, BF_ERF, BF_ERFC, BF_FLOOR, BF_CEIL, BF_TRUNC, BF_ROUND, BF_RINT,
    BF_FABS, BF_SINPI, BF_COSPI, BF_ASINH, BF_ACOSH, BF_ATANH,
    BF_POW, BF_ATAN2, BF_FMOD, BF_REMAINDER, BF_HYPOT, BF_FMIN, BF_FMAX, BF_COPYSIGN, BF_FDIM,
    BF_LDEXP, BF_FREXP, BF_ILOGB, BF_LRINT, BF_LROUND, BF_SINCOS, BF_FMA, BF_MODF,
    BF_NAN, BF_ISNAN, BF_ISINF, BF_ISFINITE, BF_SIGNBIT, BF_PRINTF, BF_VPRINTF, BF_MALLOC, BF_FREE, BF_ASSERT, BF_MEMCPY, BF_MEMSET, BF_MEMMOVE, BF_BZERO, BF_DIVMOD128, BF_TGAMMA, BF_LGAMMA, BF_LOGB
};

static const struct {
    const char *name;
    int id;
} builtins[] = {{"sin", BF_SIN}, {"cos", BF_COS}, {"tan", BF_TAN}, {"asin", BF_ASIN}, {"acos", BF_ACOS}, {"atan", BF_ATAN},
                {"sinh", BF_SINH}, {"cosh", BF_COSH}, {"tanh", BF_TANH}, {"exp", BF_EXP}, {"exp2", BF_EXP2}, {"exp10", BF_EXP10},
                {"expm1", BF_EXPM1}, {"log", BF_LOG}, {"log2", BF_LOG2}, {"log10", BF_LOG10}, {"log1p", BF_LOG1P}, {"sqrt", BF_SQRT},
                {"rsqrt", BF_RSQRT}, {"cbrt", BF_CBRT}, {"erf", BF_ERF}, {"erfc", BF_ERFC}, {"floor", BF_FLOOR}, {"ceil", BF_CEIL},
                {"trunc", BF_TRUNC}, {"round", BF_ROUND}, {"rint", BF_RINT}, {"nearbyint", BF_RINT}, {"fabs", BF_FABS},
                {"sinpi", BF_SINPI}, {"cospi", BF_COSPI}, {"asinh", BF_ASINH}, {"acosh", BF_ACOSH}, {"atanh", BF_ATANH},
                {"pow", BF_POW}, {"atan2", BF_ATAN2}, {"fmod", BF_FMOD}, {"remainder", BF_REMAINDER}, {"hypot", BF_HYPOT},
                {"fmin", BF_FMIN}, {"fmax", BF_FMAX}, {"copysign", BF_COPYSIGN}, {"fdim", BF_FDIM}, {"ldexp", BF_LDEXP},
                {"scalbn", BF_LDEXP}, {"frexp", BF_FREXP}, {"ilogb", BF_ILOGB}, {"lrint", BF_LRINT}, {"llrint", BF_LRINT},
                {"lround", BF_LROUND}, {"llround", BF_LROUND}, {"tgamma", BF_TGAMMA}, {"lgamma", BF_LGAMMA}, {"logb", BF_LOGB}, {"sincos", BF_SINCOS}, {"fma", BF_FMA}, {"modf", BF_MODF},
                {0, 0}};

/* The number of a function the engine provides, or -1. Math functions go by their C names, with an f at the
   end for float; their arguments and results are passed as the PTX declaration says (.f32 or .f64, .reg or .param).
   A name may carry the prefix __mcuda_, which is how mcc names the library functions a kernel calls. */
int mc_builtin_id(const char *name)
{
    int i;
    size_t n;
    char plain[64];
    if (strncmp(name, "__mcuda_", 8) == 0)
        name += 8;
    /* a C++ name of the simplest kind, _Z4sqrtf or _Z3powdd: the function by its first parameter's type */
    if (name[0] == '_' && name[1] == 'Z' && name[2] >= '1' && name[2] <= '9') {
        size_t len = (size_t)atoi(name + 2);
        const char *q = name + 2;
        while (*q >= '0' && *q <= '9')
            q++;
        if (len < sizeof plain - 2 && strlen(q) > len && (q[len] == 'f' || q[len] == 'd')) {
            int id;
            memcpy(plain, q, len);
            plain[len] = 0;
            id = mc_builtin_id(plain);
            if (id >= 0 && (id >> 1) < BF_VPRINTF)
                return q[len] == 'f' ? id | 1 : id;
        }
    }
    n = strlen(name);
    if (strcmp(name, "printf") == 0)
        return BF_PRINTF << 1;
    if (strcmp(name, "isnan") == 0 || strcmp(name, "__isnan") == 0)
        return BF_ISNAN << 1;
    if (strcmp(name, "isnanf") == 0 || strcmp(name, "__isnanf") == 0)
        return BF_ISNAN << 1 | 1;
    if (strcmp(name, "isinf") == 0 || strcmp(name, "__isinf") == 0)
        return BF_ISINF << 1;
    if (strcmp(name, "isinff") == 0 || strcmp(name, "__isinff") == 0)
        return BF_ISINF << 1 | 1;
    if (strcmp(name, "isfinite") == 0 || strcmp(name, "finite") == 0 || strcmp(name, "__finite") == 0)
        return BF_ISFINITE << 1;
    if (strcmp(name, "isfinitef") == 0 || strcmp(name, "finitef") == 0 || strcmp(name, "__finitef") == 0)
        return BF_ISFINITE << 1 | 1;
    if (strcmp(name, "signbit") == 0 || strcmp(name, "__signbit") == 0)
        return BF_SIGNBIT << 1;
    if (strcmp(name, "signbitf") == 0 || strcmp(name, "__signbitf") == 0)
        return BF_SIGNBIT << 1 | 1;
    if (strcmp(name, "memmove") == 0)
        return BF_MEMMOVE << 1;
    if (strcmp(name, "bzero") == 0)
        return BF_BZERO << 1;
    if (strcmp(name, "__mcc_divmod128") == 0)
        return BF_DIVMOD128 << 1;
    if (strcmp(name, "nan") == 0)
        return BF_NAN << 1;
    if (strcmp(name, "nanf") == 0)
        return BF_NAN << 1 | 1;
    if (strcmp(name, "vprintf") == 0)
        return BF_VPRINTF << 1;
    if (strcmp(name, "malloc") == 0)
        return BF_MALLOC << 1;
    if (strcmp(name, "free") == 0)
        return BF_FREE << 1;
    if (strcmp(name, "__assertfail") == 0 || strcmp(name, "__assert_fail") == 0)
        return BF_ASSERT << 1;
    if (strcmp(name, "memcpy") == 0)
        return BF_MEMCPY << 1;
    if (strcmp(name, "memset") == 0)
        return BF_MEMSET << 1;
    for (i = 0; builtins[i].name; i++) {
        size_t k = strlen(builtins[i].name);
        if (n == k && memcmp(name, builtins[i].name, k) == 0)
            return builtins[i].id << 1;
        if (n == k + 1 && memcmp(name, builtins[i].name, k) == 0 && name[k] == 'f')
            return builtins[i].id << 1 | 1;
    }
    return -1;
}

static double math1(int id, double x)
{
    switch (id) {
    case BF_SIN:
        return sin(x);
    case BF_COS:
        return cos(x);
    case BF_TAN:
        return tan(x);
    case BF_ASIN:
        return asin(x);
    case BF_ACOS:
        return acos(x);
    case BF_ATAN:
        return atan(x);
    case BF_SINH:
        return x > -1e-3 && x < 1e-3 ? x + x * x * x / 6 : sinh(x);
    case BF_COSH:
        return cosh(x);
    case BF_TANH:
        return tanh_(x);
    case BF_EXP:
        return exp(x);
    case BF_EXP2:
        return exp2_(x);
    case BF_EXP10:
        return pow(10.0, x);
    case BF_EXPM1:
        return expm1_(x);
    case BF_LOG:
        return log(x);
    case BF_LOG2:
        return log2_(x);
    case BF_LOG10:
        return log10(x);
    case BF_LOG1P:
        return log1p_(x);
    case BF_SQRT:
        return mc_sqrt(x);
    case BF_RSQRT:
        return 1.0 / mc_sqrt(x);
    case BF_CBRT:
        return cbrt_(x);
    case BF_ERF:
        return erf_(x);
    case BF_ERFC:
        return erfc_(x);
    case BF_TGAMMA:
        return tgamma_(x);
    case BF_LGAMMA:
        return lgamma_(x);
    case BF_LOGB: {
        int e = 0;
        if (x != x)
            return x;
        if (x == 0)
            return -1 / mc_bitsd(0); /* -infinity */
        if (x - x != 0)
            return x < 0 ? -x : x;
        frexp(x, &e);
        return (double)(e - 1);
    }
    case BF_FLOOR:
        return mc_rintm(x);
    case BF_CEIL:
        return mc_rintp(x);
    case BF_TRUNC:
        return mc_rintz(x);
    case BF_ROUND:
        return mc_rinta(x);
    case BF_RINT:
        return mc_rintn(x);
    case BF_FABS:
        return mc_bitsd(mc_dbits(x) & 0x7fffffffffffffffUL);
    case BF_SINPI:
        return sinpi_(x);
    case BF_COSPI:
        return sinpi_(x + 0.5);
    case BF_ASINH:
        return x < 0 ? -log(-x + mc_sqrt(x * x + 1)) : log1p_(x + x * x / (1 + mc_sqrt(x * x + 1)));
    case BF_ACOSH:
        return log(x + mc_sqrt(x * x - 1));
    case BF_ATANH:
        return 0.5 * log1p_(2 * x / (1 - x));
    }
    return 0;
}

static double math2(int id, double x, double y)
{
    switch (id) {
    case BF_POW:
        return pow(x, y);
    case BF_ATAN2:
        return atan2(x, y);
    case BF_FMOD:
        return fmod(x, y);
    case BF_REMAINDER:
        return remainder_(x, y);
    case BF_HYPOT:
        return hypot_(x, y);
    case BF_FMIN:
        return minmax(0, x, y, 0);
    case BF_FMAX:
        return minmax(1, x, y, 0);
    case BF_COPYSIGN:
        return mc_bitsd((mc_dbits(x) & 0x7fffffffffffffffUL) | (mc_dbits(y) & 0x8000000000000000UL));
    case BF_FDIM:
        return x > y ? x - y : x != x || y != y ? x + y : 0.0;
    }
    return 0;
}

static u64 arg_bits(Thr *t, s32 *it)
{
    u64 v = 0;
    u32 n = (u32)it[2] > 8 ? 8 : (u32)it[2];
    memcpy(&v, it[0] ? (u8 *)t->R + (u64)t->f->nreg * 8 + (u32)it[1] : (u8 *)&t->R[it[1]], n);
    return v;
}

static void put_ret(Thr *t, s32 *it, u64 v)
{
    if (it[0])
        memcpy((u8 *)t->R + (u64)t->f->nreg * 8 + (u32)it[1], &v, (u32)it[2] > 8 ? 8 : (u32)it[2]);
    else
        t->R[it[1]].u = v;
}

static double argf(u64 v, int single) { return single ? (double)mc_bitsf((u32)v) : mc_bitsd(v); }
static u64 retf(double d, int single) { return single ? (u64)mc_fbits((float)d) : mc_dbits(d); }

/* printf from a kernel: the arguments lie in a buffer, each on its natural alignment: 32-bit integers (and
   whatever is narrower, promoted), 64-bit ones for l / ll / z, doubles, pointers. */
static void do_vprintf(const char *fmt, const u8 *buf, int slots)
{
    u64 off = 0;
    char spec[40], out[400];
    if (!fmt)
        return;
    while (*fmt) {
        int n = 0, wide = 0;
        if (*fmt != '%') {
            fputc(*fmt++, stdout);
            continue;
        }
        spec[n++] = *fmt++;
        while (*fmt && strchr("-+ #0123456789.", *fmt) && n < 30)
            spec[n++] = *fmt++;
        while (*fmt == 'l' || *fmt == 'h' || *fmt == 'z' || *fmt == 'j' || *fmt == 't') {
            if (*fmt != 'h')
                wide = 1;
            fmt++;
        }
        if (!*fmt)
            break;
        switch (*fmt) {
        case '%':
            fputc('%', stdout);
            break;
        case 'd':
        case 'i':
        case 'u':
        case 'x':
        case 'X':
        case 'o':
        case 'c':
            if (wide) {
                u64 v;
                off = (off + 7) & ~7UL;
                memcpy(&v, buf + off, 8);
                off += 8;
                spec[n++] = 'l';
                spec[n++] = *fmt;
                spec[n] = 0;
                sprintf(out, spec, v);
            } else {
                u32 v;
                off = (off + (slots ? 7 : 3)) & (slots ? ~7UL : ~3UL);
                memcpy(&v, buf + off, 4);
                off += slots ? 8 : 4;
                spec[n++] = *fmt;
                spec[n] = 0;
                if (*fmt == 'd' || *fmt == 'i')
                    sprintf(out, spec, (int)v);
                else
                    sprintf(out, spec, v);
            }
            fputs(out, stdout);
            break;
        case 'f':
        case 'F':
        case 'e':
        case 'E':
        case 'g':
        case 'G': {
            double v;
            off = (off + 7) & ~7UL;
            memcpy(&v, buf + off, 8);
            off += 8;
            spec[n++] = *fmt;
            spec[n] = 0;
            sprintf(out, spec, v);
            fputs(out, stdout);
            break;
        }
        case 's':
        case 'p': {
            u64 v;
            off = (off + 7) & ~7UL;
            memcpy(&v, buf + off, 8);
            off += 8;
            if (*fmt == 's')
                fputs(v ? (const char *)v : "(null)", stdout);
            else {
                sprintf(out, "0x%lx", v);
                fputs(out, stdout);
            }
            break;
        }
        default:
            fputc(*fmt, stdout);
            break;
        }
        fmt++;
    }
}

/* a double that is a whole number, as a long: what does not fit is the nearest long, a NaN the least (as cvt to
   .s64, see cvt_do). The cast alone gave what the processor gives: 0x8000000000000000 for all of them on x86-64,
   the nearest and 0 on arm64. */
static u64 d2s64(double v)
{
    if (v != v || v < -9223372036854775808.0)
        return 1UL << 63;
    return v >= 9223372036854775808.0 ? 0x7fffffffffffffffUL : (u64)(s64)v;
}

int mc_builtin_call(Blk *b, Thr *t, int id, Ins *ip)
{
    s32 *x = t->f->xtra + ip->a, *rets = x + 4, *args;
    int nr = x[2], na = x[3], single = id & 1, fn = id >> 1;
    u64 a[5], r = 0;
    int i;
    args = rets + 3 * nr;
    for (i = 0; i < 5; i++)
        a[i] = i < na ? arg_bits(t, args + 3 * i) : 0;
    switch (fn) {
    case BF_VPRINTF:
        mcuda_lock_addr(stdout);
        do_vprintf((const char *)a[0], (const u8 *)a[1], 0);
        mcuda_unlock_addr(stdout);
        r = 0;
        break;
    case BF_MALLOC:
        r = (u64)malloc(a[0]);
        break;
    case BF_FREE:
        free((void *)a[0]);
        break;
    case BF_MEMCPY:
        memcpy((void *)a[0], (void *)a[1], a[2]);
        r = a[0];
        break;
    case BF_MEMSET:
        memset((void *)a[0], (int)a[1], a[2]);
        r = a[0];
        break;
    case BF_MEMMOVE:
        memmove((void *)a[0], (void *)a[1], a[2]);
        r = a[0];
        break;
    case BF_BZERO:
        memset((void *)a[0], 0, a[1]);
        break;
    case BF_NAN:
        r = single ? 0x7fc00000UL : 0x7ff8000000000000UL;
        break;
    case BF_ISNAN: {
        double v = argf(a[0], single);
        r = v != v;
        break;
    }
    case BF_ISINF: {
        double v = argf(a[0], single);
        r = v == v && v - v != 0;
        break;
    }
    case BF_ISFINITE: {
        double v = argf(a[0], single);
        r = v - v == 0;
        break;
    }
    case BF_SIGNBIT:
        r = single ? a[0] >> 31 & 1 : a[0] >> 63;
        break;
    case BF_DIVMOD128: { /* mcc's 128-bit division: (q[4], a low, a high, b low, b high, signed): quotient, remainder */
        u64 *q = (u64 *)a[0], al = a[1], ah = a[2], bl = a[3], bh = a[4], ql = 0, qh = 0, rl = 0, rh = 0;
        int sg = na > 5 && (u32)arg_bits(t, args + 15) != 0, neg_a = 0, neg_b = 0, k;
        if (sg && (s64)ah < 0) {
            neg_a = 1;
            al = ~al + 1;
            ah = ~ah + (al == 0);
        }
        if (sg && (s64)bh < 0) {
            neg_b = 1;
            bl = ~bl + 1;
            bh = ~bh + (bl == 0);
        }
        if (bl | bh)
            for (k = 127; k >= 0; k--) {
                u64 bit = k >= 64 ? ah >> (k - 64) & 1 : al >> k & 1;
                rh = rh << 1 | rl >> 63;
                rl = rl << 1 | bit;
                if (rh > bh || (rh == bh && rl >= bl)) {
                    rh = rh - bh - (rl < bl);
                    rl -= bl;
                    if (k >= 64)
                        qh |= 1UL << (k - 64);
                    else
                        ql |= 1UL << k;
                }
            }
        if (neg_a != neg_b) {
            ql = ~ql + 1;
            qh = ~qh + (ql == 0);
        }
        if (neg_a) {
            rl = ~rl + 1;
            rh = ~rh + (rl == 0);
        }
        q[0] = ql;
        q[1] = qh;
        q[2] = rl;
        q[3] = rh;
        break;
    }
    case BF_PRINTF: { /* as mcc passes them: every argument a parameter of its own, in order */
        u64 v[32];
        memset(v, 0, sizeof v);
        for (i = 1; i < na && i <= 32; i++)
            v[i - 1] = arg_bits(t, args + 3 * i);
        if (a[0]) {
            mcuda_lock_addr(stdout);
            do_vprintf((const char *)a[0], (const u8 *)v, 1);
            mcuda_unlock_addr(stdout);
        }
        r = 0;
        break;
    }
    case BF_ASSERT: {
        char msg[260];
        sprintf(msg, "assertion failed: %.80s, file %.60s, line %u, function %.60s", a[0] ? (const char *)a[0] : "?",
                a[1] ? (const char *)a[1] : "?", (u32)a[2], a[3] ? (const char *)a[3] : "?");
        mc_fault(b, t, "%s", msg, 0);
        return -1;
    }
    case BF_LDEXP:
        r = retf(ldexp(argf(a[0], single), (int)(s32)a[1]), single);
        break;
    case BF_FREXP: {
        int e = 0;
        r = retf(frexp(argf(a[0], single), &e), single);
        if (a[1])
            *(int *)a[1] = e;
        break;
    }
    case BF_ILOGB: {
        int e = 0;
        double v = argf(a[0], single);
        if (v == 0)
            r = 0x80000000U;
        else if (v != v || v > 1.7e308 || v < -1.7e308)
            r = 0x7fffffffU;
        else {
            frexp(v, &e);
            r = (u32)(e - 1);
        }
        break;
    }
    case BF_LRINT:
        r = d2s64(mc_rintn(argf(a[0], single)));
        break;
    case BF_LROUND:
        r = d2s64(mc_rinta(argf(a[0], single)));
        break;
    case BF_SINCOS: {
        double v = argf(a[0], single), s = sin(v), c = cos(v);
        if (single) {
            *(float *)a[1] = (float)s;
            *(float *)a[2] = (float)c;
        } else {
            *(double *)a[1] = s;
            *(double *)a[2] = c;
        }
        break;
    }
    case BF_FMA:
        if (single)
            r = mc_fbits(mc_fmaf(mc_bitsf((u32)a[0]), mc_bitsf((u32)a[1]), mc_bitsf((u32)a[2])));
        else
            r = mc_dbits(mc_fma(mc_bitsd(a[0]), mc_bitsd(a[1]), mc_bitsd(a[2])));
        break;
    case BF_MODF: {
        double v = argf(a[0], single), ip2 = mc_rintz(v);
        if (single)
            *(float *)a[1] = (float)ip2;
        else
            *(double *)a[1] = ip2;
        r = retf(v - ip2, single);
        break;
    }
    default:
        if (fn >= BF_POW && fn <= BF_FDIM)
            r = retf(math2(fn, argf(a[0], single), argf(a[1], single)), single);
        else {
            r = retf(math1(fn, argf(a[0], single)), single);
            /* the device's float from rounding what is not a number (cvt.rni.f32.f32 and its kin, seen on an
               RTX 3070): all the bits below the sign; a double keeps its own */
            if (single && fn >= BF_FLOOR && fn <= BF_RINT && (r & 0x7fffffffU) > 0x7f800000U)
                r = 0x7fffffffU;
        }
        break;
    }
    if (nr)
        put_ret(t, rets, r);
    return 0;
}

/* ---- tcgen05, mbarrier and TMA (ptxparse.c do_tc5): every asynchronous operation is done when it is issued ---- */

/* the block's shared memory at a shared-window offset or a generic address of it; 0 outside */
static u8 *tc5_sh(Blk *b, u64 a, u64 n)
{
    if (a + n <= b->shared_size)
        return b->shared + a;
    if (a >= (u64)b->shared && a + n <= (u64)b->shared + b->shared_size)
        return (u8 *)a;
    return 0;
}
/* an mbarrier (our own layout of its 64 bits: arrivals pending 0..19, expected 20..39, the transaction bytes pending
   40..61 (signed: a copy may complete before its bytes are expected), the phase 63). Its phase completes when no
   arrival and no byte is pending. */
static void mb_update(u64 *w, u32 cnt, s64 tx)
{
    u64 v = *w, pend = v & 0xfffff, exp = v >> 20 & 0xfffff;
    s64 t = (s64)(v << 2) >> 42; /* bits 40..61, sign-extended */
    pend = pend > cnt ? pend - cnt : 0;
    t += tx;
    if (!pend && !t)
        v ^= 1ULL << 63, pend = exp;
    *w = (v & (1ULL << 63)) | (u64)(t & 0x3fffff) << 40 | exp << 20 | pend;
}
static void mb_arrive(u64 *w, u32 cnt)
{
    mb_update(w, cnt, 0);
}
/* a shared address (a window offset or a generic address of the block's shared memory) as a window offset */
static u64 tc5_off(Blk *b, u64 a)
{
    return a >= (u64)b->shared && a < (u64)b->shared + b->shared_size ? a - (u64)b->shared : a;
}
/* cp.async.bulk.tensor: the box at coordinates c of tensor map m between global memory and shared memory at window
   offset so (dense, the innermost dimension first, its 16-byte pieces swizzled as the map says). Loads fill outside
   the tensor with zeros (NaN with the map's NaN fill); stores leave it. The box's bytes, or -1 for a bad address. */
static s64 tma_copy(Blk *b, const McTmap *m, u64 so, const s32 *c, int ld)
{
    u32 n[5] = {1, 1, 1, 1, 1}, j[5] = {0, 0, 0, 0, 0}, i, k, d, rowb;
    u64 tot = 1, off = 0;
    for (d = 0; d < m->rank; d++)
        n[d] = (m->box[d] + m->estr[d] - 1) / m->estr[d], tot *= n[d];
    rowb = n[0] * m->esz;
    for (;;) {
        /* one row of the innermost dimension at the outer indices j[1..] */
        int outer = 1;
        u64 g = m->g;
        for (d = 1; d < m->rank; d++) {
            s64 cc = (s64)c[d] + (s64)j[d] * m->estr[d];
            if (cc < 0 || cc >= m->dim[d])
                outer = 0;
            g += (u64)cc * m->str[d];
        }
        for (i = 0; i < n[0]; i++) {
            s64 c0 = (s64)c[0] + (s64)i * m->estr[0];
            u64 a = so + off + (u64)i * m->esz;
            u8 *sp;
            if (m->swz)
                a ^= (a >> 7 & (m->swz / 16 - 1)) << 4;
            if (!(sp = tc5_sh(b, a, m->esz)))
                return -1;
            if (outer && c0 >= 0 && c0 < m->dim[0]) {
                u8 *gp = (u8 *)(g + (u64)c0 * m->esz);
                if ((u64)gp < 4096)
                    return -1;
                if (ld)
                    memcpy(sp, gp, m->esz);
                else
                    memcpy(gp, sp, m->esz);
            } else if (ld) {
                memset(sp, 0, m->esz);
                if (m->nanfill && (m->dtype == 6 || m->dtype == 9))
                    sp[0] = 0xff, sp[1] = 0x7f;
                else if (m->nanfill && (m->dtype == 7 || m->dtype >= 10))
                    sp[0] = sp[1] = sp[2] = 0xff, sp[3] = 0x7f;
                else if (m->nanfill && m->dtype == 8)
                    memset(sp, 0xff, 7), sp[7] = 0x7f;
            }
        }
        off += rowb;
        for (k = 1; k < m->rank; k++) {
            if (++j[k] < n[k])
                break;
            j[k] = 0;
        }
        if (k >= m->rank)
            break;
    }
    return (s64)(tot * m->esz);
}
/* byte i of row `row` of an mma operand in shared memory, by its descriptor (start, leading and stride byte offsets):
   K-major, no swizzle (cores of 8 rows x 16 bytes) or the 128-byte one (rows of 128 bytes, their 16-byte pieces
   exchanged: an address's bits 4..6 xor its bits 7..9) */
static u8 *tc5_elt(Blk *b, u64 desc, u32 row, u32 byte, int *bad)
{
    u64 st = (desc & 0x3fff) << 4, lbo = (desc >> 16 & 0x3fff) << 4, sbo = (desc >> 32 & 0x3fff) << 4, a;
    int sw = (int)(desc >> 61 & 7);
    u8 *p;
    if (sw == 0)
        a = st + (row / 8) * sbo + (byte / 16) * lbo + (row % 8) * 16 + byte % 16;
    else if (sw == 2) {
        a = st + (row / 8) * sbo + (row % 8) * 128 + byte;
        a ^= (a >> 7 & 7) << 4;
    } else {
        *bad = 1;
        return 0;
    }
    p = tc5_sh(b, a, 1);
    if (!p)
        *bad = 1;
    return p;
}

int mc_tc5(Blk *b, Thr *t, Ins *ip)
{
    Slot *R = t->R;
    const s32 *x = t->f->xtra + ip->e + 1;
    u64 a;
    u8 *p;
    if (!b->tmem && ip->aux < T5_COMMIT) {
        b->tmem = (u32 *)calloc(128 * 512, 4);
        if (!b->tmem) {
            mc_fault(b, t, "tcgen05: no memory for the tensor memory%s", "", 0);
            return -1;
        }
    }
#define XA() (R[x[0]].u + (u64)(s64)x[1])
    switch (ip->aux) {
    case T5_ALLOC: {
        u32 n = R[x[2]].w, c = b->tmem_next;
        if (t->lane)
            return 0; /* (a warp's: its lane 0 takes the columns) */
        if (n < 32 || (n & (n - 1)) || n > 512 || c + n > 512) {
            mc_fault(b, t, "tcgen05.alloc%s: a power of 2 from 32 to 512 columns, in all 512 a block (asked %lu)", "", n);
            return -1;
        }
        b->tmem_next = c + n;
        a = XA();
        if (!(p = tc5_sh(b, a, 4)))
            goto bad;
        *(u32 *)p = c;
        return 0;
    }
    case T5_DEALLOC: {
        u32 c = R[x[0]].w & 0xffff, n = R[x[1]].w;
        if (!t->lane && c + n == b->tmem_next)
            b->tmem_next = c;
        return 0;
    }
    case T5_LD:
    case T5_ST: {
        u32 ta = (u32)XA(), lane = (ta >> 16) + t->lane, col = ta & 0xffff, n = (u32)x[2], i;
        if (lane >= 128 || col + n > 512)
            goto badt;
        for (i = 0; i < n; i++)
            if (ip->aux == T5_LD)
                R[x[3 + i]].u = b->tmem[lane * 512 + col + i];
            else
                b->tmem[lane * 512 + col + i] = R[x[3 + i]].w;
        return 0;
    }
    case T5_CP: {
        u64 d = R[x[3]].u;
        u32 ta = R[x[1]].w + (u32)x[2], col = ta & 0xffff, rows = x[0] ? 128 : 32, r, q, w;
        int bad = 0;
        if (col + 4 > 512 || (ta >> 16) + rows + (x[0] ? 0 : 96) > 128)
            goto badt;
        for (r = 0; r < rows; r++) {
            u8 *s = tc5_elt(b, d & ~(7ULL << 61), r, 0, &bad);
            if (bad)
                goto bad;
            for (q = 0; q < (x[0] ? 1u : 4u); q++)
                for (w = 0; w < 4; w++)
                    memcpy(&b->tmem[((ta >> 16) + r + q * 32) * 512 + col + w], s + 4 * w, 4);
        }
        return 0;
    }
    case T5_MMA: {
        int kind = x[0], vec = x[1], eb, ta, tb, kind4 = kind >= 4, bad = 0;
        u32 dt = (u32)(R[x[2]].u + (u64)(s64)x[3]), id = R[x[6]].w, M = (id >> 24 & 31) << 4, N = (id >> 17 & 63) << 3, K, i, j, k;
        u64 ad = R[x[4]].u, bd = R[x[5]].u;
        int acc = (int)(R[x[11]].w & 1), bs = kind >= 3;
        u32 sfa = bs ? (u32)(R[x[7]].u + (u64)(s64)x[8]) : 0, sfb = bs ? (u32)(R[x[9]].u + (u64)(s64)x[10]) : 0, nsc = 1;
        u32 asf = id >> 29 & 3, bsf = id >> 4 & 3;
        int fa = (int)(id >> 7 & 7), fb = (int)(id >> 10 & 7), ue8 = (int)(id >> 23 & 1);
        if (M != 128 || N < 8 || N > 256 || (id >> 15 & 3) || (!bs && (id >> 4 & 3) != 1)) {
            mc_fault(b, t, "tcgen05.mma%s: only M 128, K-major A and B and f32 sums run on the CPU (instruction descriptor %lx)", "", id);
            return -1;
        }
        switch (kind) { /* the elements: their bits and kind for mma_dec */
        case 0: eb = 16, ta = fa == 1, tb = fb == 1; break;
        case 1: eb = 32, ta = tb = 2; break;
        case 2: case 3: eb = 8, ta = fa == 0 ? 5 : fa == 1 ? 6 : -1, tb = fb == 0 ? 5 : fb == 1 ? 6 : -1; break;
        default: eb = 4, ta = tb = 7; break;
        }
        if (ta < 0 || tb < 0) {
            mc_fault(b, t, "tcgen05.mma%s: only e4m3 / e5m2 run on the CPU under kind::f8f6f4 (descriptor %lx)", "", id);
            return -1;
        }
        K = 256 / (u32)eb;
        if (bs)
            nsc = vec > 0 ? (u32)vec : vec < 0 ? K / (u32)-vec : kind == 3 ? 1 : kind == 4 ? 2 : 4;
        if ((dt & 0xffff) + N > 512 || (dt >> 16))
            goto badt;
        for (i = 0; i < M; i++)
            for (j = 0; j < N; j++) {
                double s = 0;
                u32 *d = &b->tmem[i * 512 + (dt & 0xffff) + j];
                float r;
                for (k = 0; k < K; k++) {
                    u32 bo = k * (u32)eb / 8, ea, eb2;
                    u8 *pa = tc5_elt(b, ad, i, bo, &bad), *pb = tc5_elt(b, bd, j, bo, &bad);
                    double va, vb;
                    if (bad)
                        goto bad;
                    ea = eb == 32 ? *(u32 *)pa : eb == 16 ? *(u16 *)pa : eb == 8 ? *pa : (u32)(*pa >> (k & 1) * 4 & 15);
                    eb2 = eb == 32 ? *(u32 *)pb : eb == 16 ? *(u16 *)pb : eb == 8 ? *pb : (u32)(*pb >> (k & 1) * 4 & 15);
                    va = mma_dec(ta, ea, kind4), vb = mma_dec(tb, eb2, kind4);
                    if (id >> 13 & 1)
                        va = -va;
                    if (id >> 14 & 1)
                        vb = -vb;
                    if (bs) {
                        /* row i's scales: lane i, column sfa + i / 32 (as a 32x128b.warpx4 copy of a chunk leaves them),
                           the byte of K block q from the descriptor's scale id */
                        u32 q = k / (K / nsc), ca = (b->tmem[i * 512 + (sfa & 0xffff) + i / 32] >> 8 * (asf + q)) & 0xff,
                            cb = (b->tmem[(j % 128) * 512 + (sfb & 0xffff) + j / 32] >> 8 * (bsf + q)) & 0xff;
                        va *= ue8 ? mc_dec_ue8m0(ca) : mc_dec(&mc_fmt_e4m3, ca & 0x7f);
                        vb *= ue8 ? mc_dec_ue8m0(cb) : mc_dec(&mc_fmt_e4m3, cb & 0x7f);
                    }
                    s += va * vb;
                }
                r = (float)((acc ? (double)mc_bitsf(*d) : 0.0) + s);
                memcpy(d, &r, 4);
            }
        return 0;
    }
    case T5_COMMIT:
    case MB_ARRIVE:
    case MB_EXPECT:
    case MB_INVAL:
    case MB_INIT:
    case MB_WAIT: {
        u64 *w;
        a = XA();
        if (!(p = tc5_sh(b, a, 8)) || ((u64)p & 7))
            goto bad;
        w = (u64 *)p;
        switch (ip->aux) {
        case MB_INIT:
            *w = (u64)(R[x[2]].w & 0xfffff) << 20 | (R[x[2]].w & 0xfffff);
            break;
        case MB_ARRIVE: {
            u32 v = x[2] == NOSLOT ? 1 : R[x[2]].w;
            if (ip->d)
                R[ip->d].u = *w >> 63;
            if (x[3])
                mb_update(w, 1, v); /* arrive.expect_tx: the bytes, then the arrival */
            else
                mb_update(w, v, 0);
            break;
        }
        case MB_EXPECT:
            mb_update(w, 0, R[x[2]].w);
            break;
        case T5_COMMIT:
            mb_arrive(w, 1);
            break;
        case MB_WAIT:
            R[ip->d].u = (*w >> 63) != (R[x[2]].u & 1);
            break;
        default:
            break;
        }
        return 0;
    }
    case TMA_LD:
    case TMA_ST: {
        u64 so = tc5_off(b, XA()), ga = R[x[2]].u + (u64)(s64)x[3];
        const McTmap *m = (const McTmap *)ga;
        s32 c[5] = {0, 0, 0, 0, 0};
        int d, nd = x[6];
        s64 nb;
        u8 *mp = 0;
        if (x[4] != NOSLOT && (!(mp = tc5_sh(b, R[x[4]].u + (u64)(s64)x[5], 8)) || ((u64)mp & 7)))
            goto bad;
        if (ga < 4096 || (ga & 63) || m->magic != MC_TMAP_MAGIC || (u32)nd != m->rank) {
            mc_fault(b, t, "cp.async.bulk.tensor%s: not a tensor map of as many dimensions (cuTensorMapEncodeTiled)", "", 0);
            return -1;
        }
        if (m->swz && (so & (m->swz == 128 ? 1023 : m->swz == 64 ? 511 : 255))) {
            mc_fault(b, t, "cp.async.bulk.tensor%s: a swizzled box's shared memory not aligned to its pattern", "", 0);
            return -1;
        }
        for (d = 0; d < nd; d++)
            c[d] = (s32)R[x[7 + d]].w;
        if ((nb = tma_copy(b, m, so, c, ip->aux == TMA_LD)) < 0)
            goto bad;
        if (mp)
            mb_update((u64 *)mp, 0, -nb);
        return 0;
    }
    case BULK_LD:
    case BULK_ST: {
        u64 a0 = XA(), a1 = R[x[2]].u + (u64)(s64)x[3], nb = R[x[4]].w;
        u8 *sp = tc5_sh(b, ip->aux == BULK_LD ? a0 : a1, nb), *gp = (u8 *)(ip->aux == BULK_LD ? a1 : a0), *mp = 0;
        if (!sp || (nb & 15))
            goto bad;
        if (x[5] != NOSLOT && (!(mp = tc5_sh(b, R[x[5]].u + (u64)(s64)x[6], 8)) || ((u64)mp & 7)))
            goto bad;
        if (nb && (u64)gp < 4096)
            goto bad;
        if (ip->aux == BULK_LD)
            memcpy(sp, gp, nb);
        else
            memcpy(gp, sp, nb);
        if (mp)
            mb_update((u64 *)mp, 0, -(s64)nb);
        return 0;
    }
    }
    return 0;
bad:
    mc_fault(b, t, "tcgen05 / mbarrier%s: an address outside the block's shared memory", "", 0);
    return -1;
badt:
    mc_fault(b, t, "tcgen05%s: a tensor memory address outside 128 lanes x 512 columns", "", 0);
    return -1;
#undef XA
}

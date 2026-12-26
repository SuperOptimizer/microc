/* px_ra.c - registers for a selected function (px_isel.h): each virtual register gets one of the machine's for
 * the whole of its life (linear scan over live intervals).
 *
 * The machine: R0 ... R254 of 32 bits (R1 is the kernel's stack pointer and is left alone; a 64-bit value is
 * an even register and the next), P0 ... P6. An interval runs from the first to the last instruction at which
 * the register is alive (liveness over the blocks, so a loop keeps what it needs), with no holes.
 *
 * When more are alive at once than the machine has, the ones alive there whose intervals reach furthest are
 * put in the frame (above the function's local variables, from R1): each instruction that names one gets a
 * register of its own for it, loaded before the instruction if it reads it and stored after if it writes it,
 * and the allocation is tried again. Predicates and vectors of four are never put there. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "px.h"
#include "px_isel.h"
#include "px_asm.h"

#define NREG 255
#define NPRED 7
/* (those given out: sm_8x and sm_10x keep P6 for px_sm8x.c, which makes a 64-bit sum or compare of two instructions) */
#define NPRED_USE (SASS_SM8X || SASS_SM10X ? 6 : NPRED)

static int ends_block(const struct px_minsn *mi)
{
    return mi->target >= 0 || (mi->text[0] == 'E' && !strcmp(mi->text, "EXIT"));
}

/* strstr(t, "MMA") != 0, without libc's generic search for a needle of three */
static int has_mma(const char *t)
{
    for (; *t; t++)
        if (t[0] == 'M' && t[1] == 'M' && t[2] == 'A')
            return 1;
    return 0;
}

/* how many machine registers a virtual one takes */
static int width(int kind)
{
    return kind == PX_R_B128 ? 4 : kind == PX_R_B64 || kind == PX_R_F64 ? 2 : 1;
}

static int wide(int kind)
{
    return width(kind) > 1;
}

/* What names 64 bits (.64, WIDE, S64, F64 ...), a double's arithmetic and the matrix products: they read and write their
   64-bit registers whole */
static int ra_op64(const struct px_minsn *mi)
{
    char m[40];
    int n = 0;
    const char *p = mi->text;
    while (*p && *p != ' ' && n < 39)
        m[n++] = *p++;
    m[n] = 0;
    if (m[0] == 'D' || !strncmp(m, "CS2R", 4))
        return 1;
    /* (strstr of each in one pass: five strstr were 1% of own SASS's time) */
    for (p = m; *p; p++)
        if ((p[0] == '6' && p[1] == '4') || (p[0] == 'W' && p[1] == 'I' && p[2] == 'D' && p[3] == 'E') || (p[0] == '1' && p[1] == '2' && p[2] == '8') ||
            (p[0] == 'M' && p[1] == 'M' && p[2] == 'A') || (p[0] == 'L' && p[1] == 'D' && p[2] == 'S' && p[3] == 'M'))
            return 1;
    return 0;
}

/* A 32-bit instruction writing the low half of a 64-bit register (def 1, half 0) keeps the upper half where that is
   read before it is written again: isel's convention (cleanup marks the write 2 where the upper half is dead, but not
   everywhere), where this allocator took every such write for a whole one. "SHF.R.U32.HI V, RZ, 0x1b, W" whose upper
   half an earlier "MOV Vh, RZ" made and an unrolled copy's "MOV Vh, Vh" read again: the upper half's register was free
   before it and another value took it (lasagna's fp8 map, CUDA error 700). The rest of the block is looked at: a read of
   Vh, or of V by a 64-bit instruction, before a write of Vh - or the block's end - and the write is a part. PX_NOLO32 */
static int ra_lo32(const struct px_mfunc *o, int i, int k)
{
    const struct px_minsn *mi = &o->i[i];
    int v = mi->op[k].v, j, q, n;
    if (width(o->vkind[v]) != 2 || mi->op[k].def != 1 || mi->op[k].half || ra_op64(mi) || getenv("PX_NOLO32"))
        return 0;
    for (j = i + 1, n = 0; j < o->ni && n < 256; j++, n++) {
        const struct px_minsn *m2 = &o->i[j];
        int w64 = ra_op64(m2), kill = 0;
        if (m2->label >= 0)
            return 1;
        for (q = 0; q < m2->nop; q++)
            if (m2->op[q].v == v && !m2->op[q].def && (m2->op[q].half == 1 || w64))
                return 1;
        for (q = 0; q < m2->nop; q++)
            if (m2->op[q].v == v && m2->op[q].def && m2->guard < 0 && m2->op[q].def != 3 && (m2->op[q].half == 1 || (w64 && !m2->op[q].half)))
                kill = 1;
        if (kill)
            return 0;
        if (m2->target >= 0)
            return 1;
    }
    return 1;
}

struct iv {
    int v, a, b;
};

static int cmp_iv(const void *x, const void *y)
{
    const struct iv *p = (const struct iv *)x, *q = (const struct iv *)y;
    return p->a != q->a ? (p->a < q->a ? -1 : 1) : (p->v < q->v ? -1 : p->v > q->v);
}



/* ---- the stretches a register is alive in (px_ra's own way, PX_RAHULL: one stretch from the first to the last) ----
 * A place is half an instruction: 2 i where instruction i reads, 2 i + 1 where it writes. */
struct sg {
    int v, s, e;
};

static int cmp_sg(const void *x, const void *y)
{
    const struct sg *p = (const struct sg *)x, *q = (const struct sg *)y;
    return p->v != q->v ? (p->v < q->v ? -1 : 1) : (p->s < q->s ? -1 : p->s > q->s);
}

/* (whole words at a time: the bits s..e of m, s <= e, both >= 0) */
static int bm_any(const unsigned long *m, int s, int e)
{
    int ws = s >> 6, we = e >> 6;
    unsigned long lo, hi;
    if (s > e)
        return 0;
    lo = ~0ul << (s & 63);
    hi = ~0ul >> (63 - (e & 63));
    if (ws == we)
        return (m[ws] & lo & hi) != 0;
    if (m[ws] & lo)
        return 1;
    for (ws++; ws < we; ws++)
        if (m[ws])
            return 1;
    return (m[we] & hi) != 0;
}

static void bm_put(unsigned long *m, int s, int e, int on)
{
    int ws = s >> 6, we = e >> 6;
    unsigned long lo, hi;
    if (s > e)
        return;
    lo = ~0ul << (s & 63);
    hi = ~0ul >> (63 - (e & 63));
    if (ws == we) {
        if (on)
            m[ws] |= lo & hi;
        else
            m[ws] &= ~(lo & hi);
        return;
    }
    if (on)
        m[ws] |= lo;
    else
        m[ws] &= ~lo;
    for (ws++; ws < we; ws++)
        m[ws] = on ? ~0ul : 0ul;
    if (on)
        m[we] |= hi;
    else
        m[we] &= ~hi;
}

static int sg_any(const unsigned long *m, const struct sg *g, int n)
{
    int j;
    for (j = 0; j < n; j++)
        if (bm_any(m, g[j].s, g[j].e))
            return 1;
    return 0;
}

/* The same for many machine registers against one register's stretches: those stretches as one mask (vm) over the
   words w0 .. w0 + nw - 1 they span (vm_make), and a register's bits against it (vm_any). */
static int vm_make(unsigned long *vm, const struct sg *g, int n, int *w0)
{
    int j, lo = g[0].s >> 6, hi = 0;
    for (j = 0; j < n; j++)
        if (g[j].e >> 6 > hi)
            hi = g[j].e >> 6;
    memset(vm, 0, (size_t)(hi - lo + 1) * sizeof *vm);
    for (j = 0; j < n; j++)
        bm_put(vm, g[j].s - 64 * lo, g[j].e - 64 * lo, 1);
    *w0 = lo;
    return hi - lo + 1;
}

static int vm_any(const unsigned long *m, const unsigned long *vm, int w0, int nw)
{
    int k;
    m += w0;
    for (k = 0; k < nw; k++)
        if (m[k] & vm[k])
            return 1;
    return 0;
}

/* segments sorted by register, then start: a counting sort by start, then a stable one by register (what
   qsort with cmp_sg makes; of segments with the same register and start, the order may differ, and nothing
   after depends on it: they are merged into one) */
static void sg_sort(struct sg *sg, int n, int nv, int npl)
{
    struct sg *t = (struct sg *)malloc(((size_t)n + 1) * sizeof *t);
    int *cnt = (int *)malloc(((size_t)(nv > npl ? nv : npl) + 2) * sizeof(int)), i, k;
    for (k = 0; k <= npl; k++)
        cnt[k] = 0;
    for (i = 0; i < n; i++)
        cnt[sg[i].s + 1]++;
    for (k = 0; k < npl; k++)
        cnt[k + 1] += cnt[k];
    for (i = 0; i < n; i++)
        t[cnt[sg[i].s]++] = sg[i];
    for (k = 0; k <= nv; k++)
        cnt[k] = 0;
    for (i = 0; i < n; i++)
        cnt[t[i].v + 1]++;
    for (k = 0; k < nv; k++)
        cnt[k + 1] += cnt[k];
    for (i = 0; i < n; i++)
        sg[cnt[t[i].v]++] = t[i];
    free(t);
    free(cnt);
}

static int sg_meet(const struct sg *a, int na, const struct sg *b, int nb)
{
    int i = 0, j = 0;
    while (i < na && j < nb) {
        if (a[i].e < b[j].s)
            i++;
        else if (b[j].e < a[i].s)
            j++;
        else
            return 1;
    }
    return 0;
}

struct ord {
    int v, s;
};

static int cmp_ord(const void *x, const void *y)
{
    const struct ord *p = (const struct ord *)x, *q = (const struct ord *)y;
    return p->s != q->s ? (p->s < q->s ? -1 : 1) : (p->v < q->v ? -1 : p->v > q->v);
}

/* ord by cmp_ord: made in the order of v, each v once, so a stable counting sort by s gives it (qsort was 1% of own
   SASS's time); where an s is out of 0 .. npl - 1, or v is not rising, qsort */
static void ord_sort(struct ord *ord, int nord, int npl)
{
    int i, *cnt;
    struct ord *t;
    for (i = 0; i < nord; i++)
        if (ord[i].s < 0 || ord[i].s >= npl || (i && ord[i].v <= ord[i - 1].v))
            break;
    if (i < nord || nord < 2) {
        qsort(ord, (size_t)nord, sizeof *ord, cmp_ord);
        return;
    }
    cnt = (int *)calloc((size_t)npl + 1, sizeof(int));
    t = (struct ord *)malloc((size_t)nord * sizeof *t);
    for (i = 0; i < nord; i++)
        cnt[ord[i].s + 1]++;
    for (i = 0; i < npl; i++)
        cnt[i + 1] += cnt[i];
    for (i = 0; i < nord; i++)
        t[cnt[ord[i].s]++] = ord[i];
    memcpy(ord, t, (size_t)nord * sizeof *t);
    free(t);
    free(cnt);
}

/* How many registers the function may name. A kernel says how many threads a block has at most (.maxntid) and
   how many blocks must fit a multiprocessor at once (.minnctapersm): the multiprocessor's 65536 registers are
   shared out among those threads, whole warps of them, and the count the cubin states is two more than are
   named. .maxnreg is a limit by itself. */
int px_ra_maxreg;
int px_ra_nofull; /* (px_compile1: PX_RAFULL's try needed a frame - made again with the 2 kept back) */
int px_ra_nomincta; /* 1: .minnctapersm is not kept to (px_compile's last try, where the packs alone are more) */
int px_ra_noregion; /* 1: no region spilling (ra_region; px_compile tries both) */
int px_ra_s2r; /* 1: SR_CTAID.* is not read again at each place that reads it (rm_ok) */

static int reg_limit(const struct px_func *f)
{
    long lim = NREG - 2, thr = 1, k; /* (the count the cubin states, two more, is at most 255) */
    /* (PX_RAFULL=1: the threads' share of the register file whole. The cubin states the count allocated where there
       is no frame, two more where there is: 256 threads, two blocks, 128 as ptxas has them, where the 2 kept back left
       126 and nwc's mxf4 dconv 32x32 a 48-byte frame (ptxas none). A kernel that still needs a frame is made again
       with the 2 kept back (px_compile1), as before. Off by default until timed) */
    const long full = getenv("PX_RAFULL") && atoi(getenv("PX_RAFULL")) && !px_ra_nofull ? 0 : 2;
    if (f->maxnreg && (long)f->maxnreg - 2 < lim)
        lim = (long)f->maxnreg - 2;
    if (f->maxntid[0]) {
        for (k = 0; k < 3; k++)
            if (f->maxntid[k])
                thr *= (long)f->maxntid[k];
        /* (a block's warps count in twos: 288 threads, nine warps, take the registers of ten - with 96
           stated, as ptxas has it for them where two blocks must fit, two blocks run at once, and with 97
           one: ufsm's fp4 wgrad kernel is 1.61 ms with 90 to 96 stated and 2.13 with 97 and more.
           PX_NOEVENW: whole warps) */
        thr = (getenv("PX_NOEVENW") ? (thr + 31) / 32 * 32 : (thr + 63) / 64 * 64) * (f->minnctapersm && !px_ra_nomincta ? (long)f->minnctapersm : 1);
        /* (the count is taken in eights: 640 threads have 96 each, as ptxas gives them, and a launch with
           102 is refused) */
        if (65536 / thr / 8 * 8 - full < lim)
            lim = 65536 / thr / 8 * 8 - full;
        /* (and a launch takes a block's warps in fours: 288 threads, nine warps, are refused ("too many
           resources requested for launch") with 170 stated and run with 166, which is what ptxas states for
           ultra's weight-gradient kernel - twelve warps of 168; 640 threads, twenty warps, run with 96 and
           not with 102; PX_NOWARP4) */
        if (!getenv("PX_NOWARP4")) {
            for (thr = 1, k = 0; k < 3; k++)
                if (f->maxntid[k])
                    thr *= (long)f->maxntid[k];
            thr = (thr + 127) / 128 * 128;
            if (65536 / thr / 8 * 8 - full < lim)
                lim = 65536 / thr / 8 * 8 - full;
        }
    }
    /* (px_compile tries with fewer) */
    if (px_ra_maxreg && px_ra_maxreg < lim)
        lim = px_ra_maxreg;
    /* (PX_MAXREG: a lower limit, to try what is put in the frame) */
    if (getenv("PX_MAXREG") && atol(getenv("PX_MAXREG")) < lim)
        lim = atol(getenv("PX_MAXREG"));
    /* (PX_REGLIM: this limit whatever the directives say - to measure what the frame costs; a launch may
       be refused) */
    if (getenv("PX_REGLIM"))
        lim = atol(getenv("PX_REGLIM"));
    return lim < 16 ? 16 : (int)lim;
}

/* (for cl_lsched: the limit of the directives, not px_compile's tries with fewer - the order would be made for
   those, and the try with fewer kept for having no more instructions, the loads waiting each for itself again) */
int px_ra_limit(const struct px_func *f)
{
    int keep = px_ra_maxreg, r;
    if (!getenv("PX_LS_TIGHT"))
        px_ra_maxreg = 0;
    r = reg_limit(f);
    px_ra_maxreg = keep;
    return r;
}

/* May a register that is read for the last time at instruction mi be the one mi writes v to? The machine
   reads an instruction's registers before it writes: yes when mi only reads u and only writes v. (Not for a
   matrix product, LDSM or an atomic update, which ptxas is not seen to do it for.) PX_RA0: never. */
static int may_share(const struct px_minsn *mi, int u, int v)
{
    int k, vdef = 0;
    if (strstr(mi->text, "MMA") || !strncmp(mi->text, "LDSM", 4) || !strncmp(mi->text, "ATOM", 4) || getenv("PX_RA0"))
        return 0;
    if (mi->guard == v)
        return 0;
    for (k = 0; k < mi->nop; k++) {
        if (mi->op[k].v == u && mi->op[k].def)
            return 0;
        if (mi->op[k].v == v) {
            if (!mi->op[k].def)
                return 0;
            vdef = 1;
        }
    }
    return vdef;
}

/* a plain copy of one whole register to another: the other, else -1 */
static int copy_of(const struct px_minsn *mi, int v)
{
    if (mi->nop != 2 || mi->op[0].v != v || !mi->op[0].def || mi->op[1].def || mi->op[0].half || mi->op[1].half ||
        (strcmp(mi->text, "MOV \1" "0, \1" "1") && strcmp(mi->text, "MOV.64 \1" "0, \1" "1")))
        return -1;
    return mi->op[1].v;
}

/* ---- values that are the same in every thread ----
 * A register written once, without a guard, by an instruction that only computes from registers of that kind,
 * constants or the kernel's parameters has one value in every thread at all times. When such a register must
 * leave the machine registers it goes to a uniform register (UR16 ... UR62; ptxas keeps such values there
 * from the start) and not to the frame: R2UR after the instruction that writes it, MOV from it where it is
 * read - no load, no store. PX_NOUR: to the frame like the others. */
#define UR_BASE 0x40000000L
#define UR_FIRST 16
#define UR_LAST 62

/* PX_UHALF=1: block indices and what is made of them uniform. The block index's test compared 19 characters of the 17 of
   "S2R \1" "0, SR_CTAID." (its terminator, then past it), so SR_CTAID.X / .Y / .Z never matched; and a 64-bit register
   written as its two halves (uniform below) */
static int px_uhalf(void)
{
    static int on = -1;
    if (on < 0) on = getenv("PX_UHALF") ? atoi(getenv("PX_UHALF")) : 0;   /* (2: the block index alone, not the halves) */
    return on > 0 ? on : 0;
}
static int ur_pure(const struct px_minsn *mi)
{
    static const char *const ok[] = {"MOV", "SEL", "LOP3", "IADD", "SHF", "IMAD", "PRMT", "LEA", "ISETP", "VIMNMX", "IABS", "POPC", "BREV", "FLO", "PLOP3", 0};
    /* (what computes with floating point numbers gives the same in every thread from the same too: the scale
       and the shift of each channel of ufsm's group norm are made from the parameters, 32 of them in the
       forward kernels, and went to the frame where ptxas has them in uniform registers. PX_NOUFP) */
    static const char *const okf[] = {"FADD", "FMUL", "FFMA", "FMNMX", "FSEL", "FSETP", "I2FP", "I2F", "F2I", "F2F", "F2FP", "FRND", "MUFU", "HADD2", "HMUL2", "HFMA2", 0};
    char m[40];
    int k, n = 0;
    const char *p = mi->text;
    if (!*p || mi->guard >= 0 || mi->target >= 0 || mi->nop < 1 || mi->nop > 9 || strchr(mi->text, '%'))
        return 0;
    if (!strncmp(mi->text, "LDC", 3))
        return mi->nop == 1 && strstr(mi->text, ", c[0x0][0x") != 0;
    /* (what is the block's: where its shared memory is) */
    if (mi->nop == 1 && (!strcmp(mi->text, "S2R \1" "0, SR_CgaCtaId") || !strcmp(mi->text, "S2R \1" "0, SR_SWINHI") ||
                         (!getenv("PX_NOUCTAID") && !strncmp(mi->text, "S2R \1" "0, SR_CTAID.", px_uhalf() ? 17 : 19))))
        return !getenv("PX_NOULDS");
    if (strchr(mi->text, '['))
        return 0;
    while (*p && *p != ' ' && *p != '.' && n < 39)
        m[n++] = *p++;
    m[n] = 0;
    for (k = 0; ok[k]; k++)
        if (m[0] == ok[k][0] && !strcmp(m, ok[k]))
            return 1;
    for (k = 0; okf[k] && !getenv("PX_NOUFP"); k++)
        if (m[0] == okf[k][0] && !strcmp(m, okf[k]))
            return 1;
    return 0;
}

/* A predicate that many instructions write (the front end has one, %p0, for nearly every condition) is the
   same in every thread where it is read at instruction at, if the writes that reach there stand in the same
   straight line - no label between - without a guard and compute from uniform registers only; a write that
   reads the predicate itself ("ISETP.NE.OR p, PT, b, RZ, p") sends the look further up, one that reads
   another such predicate to that one's writes. So "setp.ne p, a, 0;
   setp.ne q, b, 0; or.pred p, p, q; selp r, 1, 0, p" of two parameters is a uniform r, as it must be to wait
   in a uniform register: ufsm's stem wgrad kernel keeps such flags, read 16 to 33 times each, and they went to
   the frame. PX_NOUPRED. */
static int upred_at(const struct px_mfunc *o, const unsigned char *u, int at, int p, int deep)
{
    int j, k;
    if (getenv("PX_NOUPRED") || deep > 4)
        return 0;
    for (j = at - 1; j >= 0 && at - j < 64; j--) {
        const struct px_minsn *mi = &o->i[j];
        int writes = 0, reads = mi->guard == p;
        for (k = 0; k < mi->nop; k++)
            if (mi->op[k].v == p) {
                if (mi->op[k].def)
                    writes = 1;
                else
                    reads = 1;
            }
        if (writes) {
            if (mi->guard >= 0 || !ur_pure(mi) || mi->op[0].v != p || !mi->op[0].def)
                return 0;
            for (k = 1; k < mi->nop; k++)
                if (mi->op[k].def || (mi->op[k].v != p && !u[mi->op[k].v] &&
                                      !(o->vkind[mi->op[k].v] == PX_R_PRED && upred_at(o, u, j, mi->op[k].v, deep + 1))))
                    return 0;
            if (!reads)
                return 1;
        }
        if (mi->label >= 0)
            return 0;
    }
    return 0;
}

static unsigned char *uniform(const struct px_mfunc *o)
{
    int nv = o->nv, i, k, ch, chl, unb = 0;
    int *ublk = 0, *ulv = 0, *uin = 0, *ul2b = 0, *ubs = 0, *ucn = 0;
    unsigned char *ucls = 0;
    unsigned char *u = (unsigned char *)calloc((size_t)nv + 1, 1), *nd = (unsigned char *)calloc((size_t)nv + 1, 1);
    int *di = (int *)malloc((size_t)(nv + 1) * sizeof(int));
    unsigned char *part = (unsigned char *)calloc((size_t)nv + 1, 1); /* written in part somewhere, or of a pack */
    unsigned char *pure = (unsigned char *)calloc((size_t)nv + 1, 1); /* ur_pure of its one write, + 1 (0: not yet asked) */
    int numd = 0;
    /* (PX_UHALF: a 64-bit register written as its two halves - "SHF.L.U32 lo, x, n; SHF.R.S32.HI hi, RZ, 0x1f, lo", a
       sign-extended block index times a stride - is the same in every thread if both writes are, one after the other in a
       straight line: h0 / h1 the writes of the low and high half, nh all writes. dconv-wgrad mxf4's addresses, the operand
       pointers plus such offsets, went to the frame and were loaded in the MMA loop: mega2 a4's q5c28be6325adc8fb 6 LDLs an
       iteration, 64 bytes of frame, ptxas none) */
    const int uhalf = px_uhalf() == 1;
    int *h0 = uhalf ? (int *)malloc((size_t)(nv + 1) * 3 * sizeof(int)) : 0, *h1 = h0 ? h0 + nv + 1 : 0, *nh = h0 ? h1 + nv + 1 : 0;
    for (i = 0; h0 && i <= nv; i++)
        h0[i] = h1[i] = -1, nh[i] = 0;
    for (i = 0; i < o->ni; i++)
        for (k = 0; k < o->i[i].nop; k++)
            if (o->i[i].op[k].def) {
                int v = o->i[i].op[k].v;
                if (h0) {
                    nh[v]++;
                    if (k == 0 && o->i[i].op[k].def == 1 && wide(o->vkind[v]) && o->vkind[v] != PX_R_B128)
                        *(o->i[i].op[k].half ? &h1[v] : &h0[v]) = i;
                }
                if (nd[v] < 2)
                    nd[v]++;
                di[v] = i;
                /* (one write of the whole register: not a half, not 32 bits of a wider one) */
                if (o->i[i].op[k].half || o->i[i].op[k].def == 3 || k != 0 ||
                    (wide(o->vkind[v]) && !strstr(o->i[i].text, "64") && !strstr(o->i[i].text, "WIDE")) || o->vkind[v] == PX_R_B128)
                    nd[v] = 2, part[v] = 1;
            }
    for (i = 0; i < o->npack; i++) {
        nd[o->pack[i].g] = 2, part[o->pack[i].g] = 1;
        for (k = 0; k < o->pack[i].n; k++)
            nd[o->pack[i].v[k]] = 2, part[o->pack[i].v[k]] = 1;
    }
    do {
        /* (a load from shared memory at an address that is the same in every thread reads the same in every
           thread of a warp where all of them run it at once: as far as no branch has gone by whose condition
           is not the same for all - cut. ufsm's forward kernels read each channel's scale and shift so, behind
           the block's barrier, and ptxas has them in uniform registers. PX_NOULDS) */
        chl = 0;
        do {
            ch = 0;
            for (i = 0; i < nv; i++)
                if (!u[i] && nd[i] == 1) {
                    const struct px_minsn *mi = &o->i[di[i]];
                    int ok;
                    if (!pure[i])
                        pure[i] = (unsigned char)(ur_pure(mi) + 1);
                    ok = pure[i] - 1;
                    for (k = 1; k < mi->nop && ok; k++)
                        if (mi->op[k].def || (!u[mi->op[k].v] && !(o->vkind[mi->op[k].v] == PX_R_PRED && upred_at(o, u, di[i], mi->op[k].v, 0))))
                            ok = 0;
                    if (ok) {
                        u[i] = 1;
                        ch = 1;
                    }
                }
            for (i = 0; h0 && i < nv; i++)   /* (PX_UHALF: the two halves) */
                if (!u[i] && nh[i] == 2 && h0[i] >= 0 && h1[i] > h0[i] && h1[i] - h0[i] < 64) {
                    int ok = 1, j, w;
                    for (j = h0[i] + 1; j <= h1[i] && ok; j++)
                        if (o->i[j].label >= 0 || o->i[j - 1].target >= 0)
                            ok = 0;
                    for (w = 0; w < 2 && ok; w++) {
                        const struct px_minsn *mi = &o->i[w ? h1[i] : h0[i]];
                        ok = mi->guard < 0 && ur_pure(mi);
                        for (k = 1; k < mi->nop && ok; k++)
                            if (mi->op[k].def || (mi->op[k].v != i && !u[mi->op[k].v]))
                                ok = 0;
                    }
                    if (ok) {
                        u[i] = 2; /* (2: written more than once - its halves - as the multi-write ones below) */
                        ch = 1;
                    }
                }
        } while (ch);
        if (getenv("PX_NOULDS"))
            break;
        /* (where the threads of a warp may run apart: from a branch on a condition that is not the same for
           all of them to the BSYNC of the region it stands in - lv, the region's number, -1 with no region
           around it: for good; 99: together. in: the innermost region open, -1 none) */
        if (!ulv) {
            int nb = 0, b_, t;
            ublk = (int *)malloc((size_t)(o->ni + 1) * 4 * sizeof(int));
            ulv = ublk + o->ni + 1, uin = ulv + o->ni + 1, ul2b = (int *)malloc((size_t)(o->nlab + 1) * sizeof(int));
            for (i = 0; i < o->nlab; i++)
                ul2b[i] = -1;
            for (i = 0; i < o->ni; i++) {
                if (i && (o->i[i].label >= 0 || o->i[i - 1].target >= 0 || !strncmp(o->i[i - 1].text, "EXIT", 4)))
                    nb++;
                ublk[i] = nb;
                if (o->i[i].label >= 0 && o->i[i].label < o->nlab)
                    ul2b[o->i[i].label] = nb;
            }
            unb = nb + 1;
            ubs = (int *)malloc((size_t)(unb + 1) * sizeof(int));
            for (i = o->ni - 1; i >= 0; i--)
                ubs[ublk[i]] = i;
            /* (what each instruction is to the regions, once: the string tests were made in every round below) */
            ucls = (unsigned char *)malloc((size_t)o->ni + 1);
            ucn = (int *)malloc(((size_t)o->ni + 1) * sizeof(int));
            for (i = 0; i < o->ni; i++) {
                const char *tx = o->i[i].text;
                ucls[i] = 0, ucn[i] = 0;
                if (!strncmp(tx, "BSSY.RECONVERGENT B", 19))
                    ucls[i] = 1, ucn[i] = atoi(tx + 19);
                else if (!strncmp(tx, "BSYNC.RECONVERGENT B", 20))
                    ucls[i] = 2, ucn[i] = atoi(tx + 20);
                else if (!strncmp(tx, "BRX", 3) || !strncmp(tx, "CALL", 4) || !strncmp(tx, "JMX", 3) || !strncmp(tx, "BREAK", 5) ||
                         !strncmp(tx, "BSSY", 4) || !strncmp(tx, "BSYNC", 5))
                    ucls[i] = 3;
            }
            (void)b_, (void)t;
        }
        {
            int b_, chd, *blv = (int *)malloc((size_t)(unb + 1) * 2 * sizeof(int)), *bin = blv + unb + 1;
            for (b_ = 0; b_ < unb; b_++)
                blv[b_] = 100, bin[b_] = -1; /* (100: not reached yet) */
            blv[0] = 99;
            do {
                chd = 0;
                for (b_ = 0; b_ < unb; b_++) {
                    int lv = blv[b_], in = bin[b_], e = b_ + 1 < unb ? ubs[b_ + 1] : o->ni, s0, s1, x;
                    if (lv == 100)
                        continue;
                    for (i = ubs[b_]; i < e; i++) {
                        const struct px_minsn *mi = &o->i[i];
                        ulv[i] = lv;
                        if (ucls[i] == 1)
                            in = ucn[i];
                        else if (ucls[i] == 2) {
                            int n = ucn[i];
                            if (lv != 99 && lv >= n)
                                lv = 99;
                            in = n - 1;
                        } else if (ucls[i] == 3)
                            lv = -1;
                        else if (mi->guard >= 0 && mi->target >= 0 && !u[mi->guard] && !upred_at(o, u, i, mi->guard, 0) && in < lv)
                            lv = in;
                    }
                    {
                        const struct px_minsn *m_ = &o->i[e - 1];
                        int unc = (m_->target >= 0 || !strncmp(m_->text, "EXIT", 4)) && m_->guard < 0 && !m_->fall;
                        s0 = !unc && b_ + 1 < unb ? b_ + 1 : -1;
                        s1 = m_->target >= 0 && m_->target < o->nlab && strncmp(m_->text, "BSSY", 4) ? ul2b[m_->target] : -1;
                        if (m_->target >= 0 && strncmp(m_->text, "BSSY", 4) && s1 < 0)
                            lv = -1, s0 = s0 < 0 && b_ + 1 < unb ? b_ + 1 : s0;
                        if (!strncmp(m_->text, "BSSY", 4) && b_ + 1 < unb)
                            s0 = b_ + 1;
                    }
                    for (x = 0; x < 2; x++) {
                        int sx = x ? s1 : s0;
                        if (sx < 0)
                            continue;
                        if (blv[sx] == 100)
                            blv[sx] = lv, bin[sx] = in, chd = 1;
                        else {
                            if (lv < blv[sx])
                                blv[sx] = lv, chd = 1;
                            if (in != bin[sx] && blv[sx] != -1)
                                blv[sx] = -1, chd = 1; /* (the regions do not nest as thought: nothing is known) */
                        }
                    }
                }
            } while (chd);
            for (b_ = 0; b_ < unb; b_++)
                if (blv[b_] == 100)
                    for (i = ubs[b_]; i < (b_ + 1 < unb ? ubs[b_ + 1] : o->ni); i++)
                        ulv[i] = -1;
            free(blv);
        }
        if (getenv("PX_ULDSLOG")) {
            int n99 = 0, nl = 0;
            for (i = 0; i < o->ni; i++) {
                n99 += ulv[i] == 99;
                if (!strncmp(o->i[i].text, "LDS", 3) && nl < 12 && o->i[i].nop > 1)
                    fprintf(stderr, "ulds:   base v%d nd %d kind %d def at %d: %.50s (guard %d nop %d)\n", o->i[i].op[1].v, nd[o->i[i].op[1].v], o->vkind[o->i[i].op[1].v], di[o->i[i].op[1].v], o->i[di[o->i[i].op[1].v]].text, o->i[di[o->i[i].op[1].v]].guard, o->i[di[o->i[i].op[1].v]].nop);
                if (!strncmp(o->i[i].text, "LDS", 3) && nl++ < 12)
                    fprintf(stderr, "ulds: %d: lv %d nop %d v %d nd %d kind %d base-uniform %d: %.40s\n", i, ulv[i], o->i[i].nop, o->i[i].op[0].v, nd[o->i[i].op[0].v],
                            o->vkind[o->i[i].op[0].v], o->i[i].nop > 1 ? u[o->i[i].op[1].v] : -1, o->i[i].text);
            }
            fprintf(stderr, "ulds: %d of %d instructions run by all threads at once\n", n99, o->ni);
        }
        for (i = 0; i < nv; i++)
            if (!u[i] && nd[i] == 1 && ulv[di[i]] == 99) {
                const struct px_minsn *mi = &o->i[di[i]];
                int ok = mi->guard < 0 && mi->nop >= 1 && mi->nop <= 3 && !strncmp(mi->text, "LDS", 3) && (mi->text[3] == ' ' || mi->text[3] == '.');
                for (k = 1; k < mi->nop && ok; k++)
                    if (mi->op[k].def || !u[mi->op[k].v])
                        ok = 0;
                if (ok) {
                    u[i] = 1;
                    chl = 1;
                }
            }
        /* (a register with more than one write is the same in every thread too if each write is of the whole
           of it, by an instruction that only computes from uniform registers or from the register itself,
           under no guard or one that is the same for all, where all threads of the warp run together: a
           quotient is "MOV q, x; @p IADD q, q, 1" once the SEL is folded, and what is computed from it - the
           bound of the inner loops of ufsm's fp4 wgrad kernel, read from the frame in each of them - was
           uniform no more. PX_NOUMD) */
        if (!getenv("PX_NOUMD")) {
            unsigned char *cand = (unsigned char *)calloc((size_t)nv + 1, 1);
            int chm;
            for (i = 0; i < nv; i++)
                cand[i] = (unsigned char)(!u[i] && nd[i] == 2 && !part[i] && o->vkind[i] != PX_R_PRED);
            for (i = 0; i < o->ni; i++)
                for (k = 1; k < o->i[i].nop; k++)
                    if (o->i[i].op[k].def)
                        cand[o->i[i].op[k].v] = 0;
            /* (taken to be uniform all together, and what does not hold so goes, until nothing goes any more:
               a remainder and the condition of its correction are made from each other) */
            for (i = 0; i < nv; i++)
                if (cand[i])
                    u[i] = 1;
            do {
                chm = 0;
                for (i = 0; i < o->ni; i++) {
                    const struct px_minsn *mi = &o->i[i];
                    struct px_minsn t;
                    int v, ok;
                    if (mi->nop < 1 || !mi->op[0].def || !cand[v = mi->op[0].v])
                        continue;
                    t = *mi;
                    t.guard = -1;
                    ok = ulv[i] == 99 && ur_pure(&t) && (mi->guard < 0 || u[mi->guard] || (o->vkind[mi->guard] == PX_R_PRED && upred_at(o, u, i, mi->guard, 0)));
                    for (k = 1; k < mi->nop && ok; k++)
                        if (!u[mi->op[k].v] && !(o->vkind[mi->op[k].v] == PX_R_PRED && upred_at(o, u, i, mi->op[k].v, 0)))
                            ok = 0;
                    if (!ok) {
                        if (getenv("PX_UMDLOG"))
                            fprintf(stderr, "umd: v%d not: at %d (lv %d): %.44s\n", v, i, ulv[i], mi->text);
                        cand[v] = 0;
                        u[v] = 0;
                        chm = 1;
                    }
                }
            } while (chm);
            for (i = 0; i < nv; i++)
                if (cand[i]) {
                    u[i] = 2; /* (2: so) */
                    chl = 1;
                    numd++;
                }
            free(cand);
        }
    } while (chl);
    if (getenv("PX_ULDSLOG"))
        fprintf(stderr, "umd: %d registers with more than one write are uniform\n", numd);
    (void)uin;
    free(ublk), free(ul2b), free(ubs), free(ucls), free(ucn);
    free(nd);
    free(part);
    free(pure);
    free(di);
    free(h0);
    return u;
}

/* Of each register: where in constant bank 0 its value stands, if its one write is a load from there (a
   parameter of the kernel) - such a register is read again from the bank where it is needed and takes neither
   a place in the frame nor a uniform register (PX_NOLDCR: it does); else -1. */
#define LDC_BASE 0x20000000L
static long *bank0(const struct px_mfunc *o)
{
    int nv = o->nv, i, k;
    long *off = (long *)malloc((size_t)(nv + 1) * sizeof(long));
    unsigned char *nd = (unsigned char *)calloc((size_t)nv + 1, 1);
    for (i = 0; i < nv; i++)
        off[i] = -1;
    for (i = 0; i < o->ni; i++)
        for (k = 0; k < o->i[i].nop; k++)
            if (o->i[i].op[k].def) {
                int v = o->i[i].op[k].v;
                const struct px_minsn *mi = &o->i[i];
                const char *b = strstr(mi->text, ", c[0x0][0x");
                if (nd[v] < 2)
                    nd[v]++;
                off[v] = -1;
                if (nd[v] == 1 && b && mi->nop == 1 && mi->guard < 0 && !mi->op[k].half && mi->op[k].def != 3 && o->vkind[v] != PX_R_B128 &&
                    (!strncmp(mi->text, "LDC \1", 5) ? !wide(o->vkind[v]) : !strncmp(mi->text, "LDC.64 \1", 8) && width(o->vkind[v]) == 2))
                    off[v] = strtol(b + 11, 0, 16);
            }
    for (i = 0; i < o->npack; i++) {
        off[o->pack[i].g] = -1;
        for (k = 0; k < o->pack[i].n; k++)
            off[o->pack[i].v[k]] = -1;
    }
    free(nd);
    return off;
}

/* the uniform register an R2UR or a parameter's LDCU writes (-1: neither); an LDCU.64 writes it and the next */
static int ur_wr(const char *t)
{
    if (!strncmp(t, "R2UR UR", 7))
        return atoi(t + 7);
    if (!strncmp(t, "LDCU UR", 7))
        return atoi(t + 7);
    if (!strncmp(t, "LDCU.64 UR", 10))
        return atoi(t + 10);
    return -1;
}

/* The loads and stores of the values that went to uniform registers (their slots are from UR_BASE), as what
   they are there. Returns the new count; *pi may be another array. */
static int ur_rewrite(struct px_minsn **pi, int n)
{
    struct px_minsn *in = *pi, *out = (struct px_minsn *)malloc(((size_t)n * 2 + 2) * sizeof *out);
    int i, m = 0;
    for (i = 0; i < n; i++) {
        struct px_minsn cur = in[i];
        const char *b = strstr(cur.text, "[R1+0x");
        long off = b ? strtol(b + 6, 0, 16) : -1;
        if (off >= LDC_BASE && off < UR_BASE && (!strncmp(cur.text, "LDL", 3) || !strncmp(cur.text, "STL", 3))) {
            /* (a parameter: read from the bank; its store is nothing) */
            if (cur.text[0] == 'L') {
                sprintf(cur.text, "LDC%s \1" "0, c[0x0][0x%lx]", cur.text[3] == '.' ? ".64" : "", off - LDC_BASE);
                out[m++] = cur;
            } else if (cur.label >= 0) {
                cur.text[0] = 0;
                cur.nop = 0;
                out[m++] = cur;
            }
        } else if (off >= UR_BASE && (!strncmp(cur.text, "LDL", 3) || !strncmp(cur.text, "STL", 3))) {
            int ur = (int)((off - UR_BASE) / 4), w64 = cur.text[3] == '.';
            const char *cb;
            struct px_minsn *ld = m > 0 ? &out[m - 1] : 0;
            if (cur.text[0] == 'L') {
                sprintf(cur.text, "MOV%s \1" "0, UR%d", w64 ? ".64" : "", ur);
                out[m++] = cur;
            } else if (!getenv("PX_NOLDCU") && cur.label < 0 && cur.nop == 1 && !cur.op[0].half && ld && ld->guard < 0 && ld->nop == 1 &&
                       ld->op[0].def == 1 && ld->op[0].v == cur.op[0].v && !ld->op[0].half && !strncmp(ld->text, w64 ? "LDC.64 \1" "0, c[0x0][0x" : "LDC \1" "0, c[0x0][0x", w64 ? 18 : 15) &&
                       (cb = strstr(ld->text, "c[0x0][0x")) != 0 && !strchr(cb + 9, '+') && !strchr(cb + 9, 'R')) {
                /* (a parameter that went to a uniform register: loaded there, LDCU, not "LDC R, c[..]" and R2UR behind it,
                   a wait for the load in every thread - mega2's map kernels had 30 such pairs in front of the one
                   element each thread makes, 1.45x ptxas's time. The LDC stays where the register it wrote is read
                   again (the spill code's cache of it); else it is gone) */
                int t = cur.op[0].v, more = 0, j, k;
                char tx[PX_MTEXT];
                for (j = i + 1; j < n && !more; j++) {
                    if (in[j].guard == t)
                        more = 1;
                    for (k = 0; k < in[j].nop && !more; k++)
                        if (in[j].op[k].v == t)
                            more = !in[j].op[k].def || in[j].guard >= 0 || in[j].op[k].def == 3 ? 1 : 2;
                }
                sprintf(tx, "LDCU%s UR%d, %.60s", w64 ? ".64" : "", ur, cb);
                if (more != 1) { /* (the LDC's register read nowhere: the LDCU in its place) */
                    strcpy(ld->text, tx);
                    ld->nop = 0;
                } else {
                    strcpy(cur.text, tx);
                    cur.nop = 0;
                    out[m++] = cur;
                }
            } else {
                sprintf(cur.text, "R2UR UR%d, \1" "0", ur);
                out[m++] = cur;
                if (w64) {
                    cur.label = -1;
                    sprintf(cur.text, "R2UR UR%d, \1" "0", ur + 1);
                    cur.op[0].half = 1;
                    out[m++] = cur;
                }
            }
        } else
            out[m++] = cur;
    }
    free(in);
    *pi = out;
    return m;
}

/* What is the same for every thread - a parameter, or computed from such alone - goes out of the machine's
   registers before anything else does: it comes back from a uniform register or the parameters' bank, where
   another value comes back from the frame and is waited for some 150 cycles. Its uses count a tenth
   (PX_RACHEAP: so many hundredths; 100: as any other). ra_cheap: which, of the first ra_ncheap. */
static const unsigned char *ra_cheap;
static int ra_ncheap;
static double ra_cheapf = 1;
#define RA_CHEAP(v_) ((v_) < ra_ncheap && ra_cheap[v_] ? ra_cheapf : 1.0)

/* 1: the registers taken lowest first (no gap after a last reader, ra_try's ragap) - where the gap leaves registers
   for memory that the lowest first does not (ra_run) */
static int ra_gap0;

/* one try; 0 with *nvict registers to put in memory (none: it cannot be helped) */
/* What the uses of a register are divided by to say how well it can go to memory: its length (PX_RADN=1),
   the root of it (2), nothing (0). */
static double ra_lenw(double len)
{
    static int mode = -1;
    double x = len, y;
    int i;
    if (mode < 0)
        mode = getenv("PX_RADN") ? atoi(getenv("PX_RADN")) : 1;
    if (mode == 1)
        return len;
    if (mode == 0)
        return 1;
    for (i = 0; i < 30; i++) {
        y = 0.5 * (x + len / x);
        x = y;
    }
    if (mode == 3) { /* (the fourth root) */
        double l2 = x;
        for (i = 0; i < 30; i++)
            x = 0.5 * (x + l2 / x);
    }
    return x;
}

/* What ra_try saw of the last function it tried, for ra_region: the places (instructions) where more 32-bit
   registers are alive than the machine has, counting what is not cheap (uniform, or from the bank), and each
   register's stretches (places 2i, 2i+1 of instruction i) */
static unsigned char *ra_over;
static int ra_nover;
static struct sg *ra_sg;
static int ra_nsg;

/* (ra_over is the last ra_try's, known only by its count of instructions: forgotten at each function's start, so
   that a function of the next text with as many never reads it - px_isel_forget) */
void px_ra_forget(void)
{
    ra_nover = -1;
}

static int ra_try(struct px_mfunc *o, const char **err, const unsigned char *nospill, int nns, int **vict, int *nvict)
{
    static char errbuf[200];
    int ni = o->ni, nv = o->nv, nb = 0, i, k, b, w = (nv + 31) / 32, ch, nstmt = o->nlab;
    int *blk = (int *)malloc((size_t)(ni + 1) * sizeof(int)), *first, *last, *lab2blk, *lo, *hi, *act, nact = 0, niv = 0;
    unsigned *in, *out, *gen, *kill;
    struct iv *ivs;
    double *cost;
    int *labpos, *depth;
    unsigned char *cnd = 0, *bunc;
    int *bsucc;
    int cndmax = getenv("PX_RACNDMAX") ? atoi(getenv("PX_RACNDMAX")) : 8;
    double cndf = getenv("PX_RACNDF") ? atoi(getenv("PX_RACNDF")) / 100.0 : 0.5;
    unsigned char usedr[NREG + 1], usedp[NPRED];
    int nreg = reg_limit(o->f), *vl = 0, nvl = 0, capvl = 0;
    *nvict = 0;
    *vict = 0;
    free(o->phys);
    o->phys = (int *)malloc((size_t)(nv + 1) * sizeof(int));
    o->nregs = 2;
    /* blocks */
    for (i = 0; i < ni; i++) {
        if (i && (o->i[i].label >= 0 || ends_block(&o->i[i - 1])))
            nb++;
        blk[i] = nb;
    }
    nb = ni ? nb + 1 : 0;
    first = (int *)malloc((size_t)(2 * nb + 2) * sizeof(int));
    last = first + nb + 1;
    lab2blk = (int *)malloc((size_t)(nstmt + 1) * sizeof(int));
    for (i = 0; i <= nstmt; i++)
        lab2blk[i] = -1;
    for (i = 0; i < ni; i++) {
        if (!i || blk[i] != blk[i - 1])
            first[blk[i]] = i;
        last[blk[i]] = i;
        if (o->i[i].label >= 0)
            lab2blk[o->i[i].label] = blk[i];
    }
    in = (unsigned *)calloc((size_t)(4 * nb + 1) * (size_t)(w + 1), sizeof(unsigned));
    out = in + (size_t)nb * w;
    gen = out + (size_t)nb * w;
    kill = gen + (size_t)nb * w;
#define BIT(set, bb, v) ((set)[(size_t)(bb) * w + ((v) >> 5)] >> ((v) & 31) & 1)
#define SET(set, bb, v) ((set)[(size_t)(bb) * w + ((v) >> 5)] |= 1u << ((v) & 31))
    for (i = 0; i < ni; i++) {
        const struct px_minsn *mi = &o->i[i];
        b = blk[i];
        if (mi->guard >= 0 && !BIT(kill, b, mi->guard))
            SET(gen, b, mi->guard);
        /* (what is read first; a 64-bit register written by halves, or anything written under a guard, is read too) */
        for (k = 0; k < mi->nop; k++) {
            /* (a write of one part of a wider register by a MOV keeps the rest: it is read too) */
            int v = mi->op[k].v, partial = mi->op[k].def && mi->op[k].def != 4 && (mi->guard >= 0 || mi->op[k].def != 2) && (mi->guard >= 0 || mi->op[k].def == 3 || (wide(o->vkind[v]) && (mi->op[k].half || !strncmp(mi->text, "MOV \1", 5) || ra_lo32(o, i, k))));
            if ((!mi->op[k].def || partial) && !BIT(kill, b, v))
                SET(gen, b, v);
        }
        for (k = 0; k < mi->nop; k++)
            if (mi->op[k].def && (mi->guard < 0 || mi->op[k].def == 4))
                SET(kill, b, mi->op[k].v);
    }
    /* (each block's ways on, once - bsucc the branch's block or -1, bunc no way to the next one: they were worked out
       in every round of the loop below, a string test and a getenv for each block each time) */
    {
        int bssyedge = getenv("PX_BSSYEDGE") != 0;
        bsucc = (int *)malloc(((size_t)nb + 1) * sizeof(int));
        bunc = (unsigned char *)malloc((size_t)nb + 1);
        for (b = 0; b < nb; b++) {
            const struct px_minsn *mi = &o->i[last[b]];
            int uncond = (mi->target >= 0 || !strcmp(mi->text, "EXIT")) && mi->guard < 0 && !mi->fall, t = mi->target >= 0 ? lab2blk[mi->target] : -1;
            /* (BSSY names where the paths meet again and goes on to the next instruction: nothing gets
               from it to there but by those paths. Taken for a way on, it made every register written on
               both sides of a branch alive from the function's first instruction - 158 of them in the fp4
               wgrad kernel, with 94 to be had. PX_BSSYEDGE: as it was) */
            if (t >= 0 && !strncmp(mi->text, "BSSY", 4) && !bssyedge)
                t = -1, uncond = 0;
            bsucc[b] = t;
            bunc[b] = (unsigned char)uncond;
        }
    }
    do {
        ch = 0;
        for (b = nb; b-- > 0;) {
            int uncond = bunc[b], t = bsucc[b];
            if (!uncond && b + 1 < nb)
                for (k = 0; k < w; k++)
                    out[(size_t)b * w + k] |= in[(size_t)(b + 1) * w + k];
            if (t >= 0)
                for (k = 0; k < w; k++)
                    out[(size_t)b * w + k] |= in[(size_t)t * w + k];
            for (k = 0; k < w; k++) {
                unsigned x = gen[(size_t)b * w + k] | (out[(size_t)b * w + k] & ~kill[(size_t)b * w + k]);
                if (x != in[(size_t)b * w + k]) {
                    in[(size_t)b * w + k] = x;
                    ch = 1;
                }
            }
        }
    } while (ch);
    free(bsucc);
    free(bunc);
    /* intervals */
    lo = (int *)malloc((size_t)(2 * nv + 2) * sizeof(int));
    hi = lo + nv + 1;
    for (i = 0; i < nv; i++) {
        lo[i] = ni;
        hi[i] = -1;
    }
#define EXT(v, p) do { if ((p) < lo[v]) lo[v] = (p); if ((p) > hi[v]) hi[v] = (p); } while (0)
    for (b = 0; b < nb; b++)
        for (k = 0; k < w; k++) {
            unsigned x = in[(size_t)b * w + k], y = out[(size_t)b * w + k];
            int q;
            for (q = 0; q < 32 && (x | y) >> q; q++) {
                if (x >> q & 1)
                    EXT(k * 32 + q, first[b]);
                if (y >> q & 1)
                    EXT(k * 32 + q, last[b]);
            }
        }
    for (i = 0; i < ni; i++) {
        if (o->i[i].guard >= 0)
            EXT(o->i[i].guard, i);
        for (k = 0; k < o->i[i].nop; k++)
            EXT(o->i[i].op[k].v, i);
    }
    /* what it would cost to keep a register in memory: its uses, those in loops counted 8 times for each loop
       around them */
    cost = (double *)calloc((size_t)nv + 1, sizeof *cost);
    labpos = (int *)malloc((size_t)(nstmt + ni + 2) * sizeof(int));
    depth = labpos + nstmt + 1;
    for (i = 0; i < ni; i++) {
        depth[i] = 0;
        if (o->i[i].label >= 0)
            labpos[o->i[i].label] = i;
    }
    if (nb <= 24000 && !getenv("PX_RA0")) {
        /* The loops a block is in: a way back is an edge to a block that every path to its source passes
           (dm: those blocks, a set for each block), the loop what reaches the source without passing that
           block. Several ways back to one block are one loop. */
        size_t W = ((size_t)nb + 63) / 64;
        unsigned long *dm = (unsigned long *)malloc(((size_t)nb + 1) * W * sizeof *dm), *tmpd = (unsigned long *)malloc((W + 1) * sizeof *tmpd);
        int *pc = (int *)calloc((size_t)nb * 5 + 8, sizeof(int)), *pl = pc + nb + 2, *bd = pl + 2 * nb + 2, *stk, *mark, sp, e, again;
        unsigned char *reach = (unsigned char *)calloc((size_t)nb + 1, 1);
        stk = (int *)malloc(((size_t)nb * 2 + 2) * sizeof(int));
        mark = stk + nb + 1;
#define SUCC(b, s0, s1) do { const struct px_minsn *m_ = &o->i[last[b]]; int u_ = (m_->target >= 0 || !strcmp(m_->text, "EXIT")) && m_->guard < 0 && !m_->fall; \
        s0 = !u_ && (b) + 1 < nb ? (b) + 1 : -1; s1 = m_->target >= 0 && strncmp(m_->text, "BSSY", 4) ? lab2blk[m_->target] : -1; } while (0)
        for (b = 0; b < nb; b++) {
            int s0, s1;
            SUCC(b, s0, s1);
            if (s0 >= 0)
                pc[s0 + 1]++;
            if (s1 >= 0)
                pc[s1 + 1]++;
        }
        for (b = 0; b < nb; b++)
            pc[b + 1] += pc[b];
        for (b = 0; b < nb; b++)
            bd[b] = pc[b];
        for (b = 0; b < nb; b++) {
            int s0, s1;
            SUCC(b, s0, s1);
            if (s0 >= 0)
                pl[bd[s0]++] = b;
            if (s1 >= 0)
                pl[bd[s1]++] = b;
        }
        /* (what can be reached at all) */
        sp = 0;
        if (nb) {
            stk[sp++] = 0;
            reach[0] = 1;
        }
        while (sp) {
            int s0, s1;
            b = stk[--sp];
            SUCC(b, s0, s1);
            if (s0 >= 0 && !reach[s0]) {
                reach[s0] = 1;
                stk[sp++] = s0;
            }
            if (s1 >= 0 && !reach[s1]) {
                reach[s1] = 1;
                stk[sp++] = s1;
            }
        }
        memset(dm, 0xff, (size_t)nb * W * sizeof *dm);
        if (nb) {
            memset(dm, 0, W * sizeof *dm);
            dm[0] = 1;
        }
        do {
            again = 0;
            for (b = 1; b < nb; b++) {
                size_t x;
                if (!reach[b])
                    continue;
                memset(tmpd, 0xff, W * sizeof *tmpd);
                for (e = pc[b]; e < pc[b + 1]; e++)
                    if (reach[pl[e]])
                        for (x = 0; x < W; x++)
                            tmpd[x] &= dm[(size_t)pl[e] * W + x];
                tmpd[(size_t)b / 64] |= 1ul << (b % 64);
                if (memcmp(tmpd, dm + (size_t)b * W, W * sizeof *tmpd)) {
                    memcpy(dm + (size_t)b * W, tmpd, W * sizeof *tmpd);
                    again = 1;
                }
            }
        } while (again);
        for (b = 0; b < nb; b++)
            bd[b] = 0, mark[b] = -1;
        for (b = 0; b < nb; b++) {
            /* (b as the head of a loop) */
            sp = 0;
            for (e = pc[b]; e < pc[b + 1]; e++) {
                int u = pl[e];
                if (reach[u] && (dm[(size_t)u * W + (size_t)b / 64] >> (b % 64) & 1) && mark[u] != b) {
                    mark[u] = b;
                    stk[sp++] = u;
                }
            }
            if (!sp)
                continue;
            if (mark[b] != b) { /* (else it goes back to itself: counted below) */
                mark[b] = b;
                bd[b]++;
            }
            while (sp) {
                int u = stk[--sp];
                bd[u]++;
                if (u == b)
                    continue;
                for (e = pc[u]; e < pc[u + 1]; e++)
                    if (reach[pl[e]] && mark[pl[e]] != b) {
                        mark[pl[e]] = b;
                        stk[sp++] = pl[e];
                    }
            }
        }
        /* How many branches a block hangs on within its loops: a block x with two ways on, one of them to
           a block s that only x leads to and that is no way out of x's loop, makes everything s dominates
           run less often than x - counted half as often below (PX_RACND=0: not; the hot path of the fp4
           wgrad kernel is the loop heads that skip their bodies, and their counters were in the frame). */
        if (!getenv("PX_RACND") || atoi(getenv("PX_RACND")) > 0) {
            int x;
            cnd = (unsigned char *)calloc((size_t)ni + 1, 1);
            for (x = 0; x < nb; x++) {
                int s0, s1, sx[2], q, nx = 0;
                if (!reach[x])
                    continue;
                SUCC(x, s0, s1);
                if (s0 < 0 || s1 < 0 || s0 == s1)
                    continue;
                if (pc[s0 + 1] - pc[s0] == 1 && bd[s0] >= bd[x])
                    sx[nx++] = s0;
                if (pc[s1 + 1] - pc[s1] == 1 && bd[s1] >= bd[x])
                    sx[nx++] = s1;
                for (q = 0; q < nx; q++)
                    for (b = 0; b < nb; b++)
                        if (reach[b] && bd[b] >= bd[x] && (dm[(size_t)b * W + (size_t)sx[q] / 64] >> (sx[q] % 64) & 1) && cnd[first[b]] < 40)
                            cnd[first[b]]++;
            }
            for (i = 0; i < ni; i++)
                cnd[i] = cnd[first[blk[i]]];
        }
        for (i = 0; i < ni; i++)
            depth[i] = bd[blk[i]] - (i ? bd[blk[i - 1]] : 0); /* (as differences: summed below) */
        free(dm);
        free(tmpd);
        free(pc);
        free(reach);
        free(stk);
    } else
        for (i = 0; i < ni; i++)
            if (o->i[i].target >= 0 && lab2blk[o->i[i].target] >= 0 && labpos[o->i[i].target] <= i && strncmp(o->i[i].text, "BSSY", 4)) {
                depth[labpos[o->i[i].target]]++;
                if (i + 1 < ni)
                    depth[i + 1]--;
            }
    for (i = 0; i < ni; i++) {
        double wt = 1;
        int d;
        if (i)
            depth[i] += depth[i - 1];
        for (d = 0; d < depth[i] && d < 6; d++)
            wt *= 8;
        for (d = 0; cnd && d < cnd[i] && d < cndmax; d++)
            wt *= cndf;
        if (o->i[i].guard >= 0)
            cost[o->i[i].guard] += wt;
        for (k = 0; k < o->i[i].nop; k++)
            cost[o->i[i].op[k].v] += wt;
    }
    if (!getenv("PX_RAHULL") && !getenv("PX_RA0")) {
        /* Each register in the stretches it is alive in, and a machine register taken only for those: two
           registers whose stretches do not meet may have the same one, though one begins before the other
           ends. In the order they begin; where none is free, the registers that are in the way at the place
           cheapest to clear go to memory, or this one if it is cheaper (uses for the length alive). */
        struct sg *sg = 0, *g2;
        int rlast[260], rhi = 0, ragap = ra_gap0 ? 0 : getenv("PX_RAGAP") ? atoi(getenv("PX_RAGAP")) : 24;
        int noaccpref = getenv("PX_NOACCPREF") != 0;
        int nsg = 0, capsg = 0, *end = (int *)malloc((size_t)(4 * nv + 4) * sizeof(int)), *lst = 0, capl = 0, *six = end + nv + 1, *sct = six + nv + 1, nl, npl = 2 * ni + 2;
        /* (whether u's intervals meet those of the value being placed, worked out once per value placed: the search for
           the place cheapest to clear asked it for every register of every place, each u once per register it holds -
           a third of own SASS's time on an attention kernel) */
        int *meet = sct + nv + 1, mst = 0;
        int *map = (int *)malloc((size_t)(nv + 1) * sizeof(int)), nord = 0, x, y, fail = 0;
        size_t W = ((size_t)npl + 63) / 64;
        unsigned long *occ = (unsigned long *)calloc((size_t)(nreg + NPRED + 1) * W, sizeof(unsigned long));
        unsigned long *vm = (unsigned long *)malloc((W + 1) * sizeof(unsigned long));
        int **own = (int **)calloc((size_t)nreg + 1, sizeof(int *)), *nown = (int *)calloc((size_t)(2 * nreg + 2), sizeof(int)), *cown = nown + nreg + 1;
        struct ord *ord = (struct ord *)malloc((size_t)(nv + 1) * sizeof *ord);
        double *len = (double *)calloc((size_t)nv + 1, sizeof(double));
#define PUSH(v_, s_, e_) do { if (nsg == capsg) { capsg = capsg ? 2 * capsg : 4096; sg = (struct sg *)realloc(sg, (size_t)capsg * sizeof *sg); } \
        sg[nsg].v = (v_); sg[nsg].s = (s_); sg[nsg].e = (e_); nsg++; } while (0)
#define LST(v_) do { if (nl == capl) { capl = capl ? 2 * capl : 1024; lst = (int *)realloc(lst, (size_t)capl * sizeof(int)); } lst[nl++] = (v_); } while (0)
        memset(meet, 0, (size_t)(nv + 1) * sizeof(int));
        for (i = 0; i < nv; i++) {
            end[i] = -1;
            map[i] = i;
            o->phys[i] = -1;
        }
        for (i = 0; i < o->npack; i++)
            for (k = 0; k < o->pack[i].n; k++)
                map[o->pack[i].v[k]] = o->pack[i].g;
        for (b = 0; b < nb; b++) {
            nl = 0;
            for (k = 0; k < w; k++) {
                unsigned yb = out[(size_t)b * w + k];
                int q;
                for (q = 0; q < 32 && yb >> q; q++)
                    if (yb >> q & 1) {
                        end[k * 32 + q] = 2 * last[b] + 1;
                        LST(k * 32 + q);
                    }
            }
            for (i = last[b]; i >= first[b]; i--) {
                const struct px_minsn *mi = &o->i[i];
                /* (noshare - a reader that keeps its source past its own issue - asked only where a read begins a stretch,
                   and PARTIAL once for each operand: the strstr over every instruction's text was 2% of own SASS's time) */
                int noshare = -1;
                unsigned char pa[PX_MAXOPS];
#define PARTIAL(k_) (mi->op[k_].def && mi->op[k_].def != 4 && (mi->guard >= 0 || mi->op[k_].def != 2) && (mi->guard >= 0 || mi->op[k_].def == 3 || \
                     (wide(o->vkind[mi->op[k_].v]) && (mi->op[k_].half || !strncmp(mi->text, "MOV \1", 5) || ra_lo32(o, i, k_)))))
                for (k = 0; k < mi->nop; k++)
                    pa[k] = (unsigned char)(mi->op[k].def && PARTIAL(k));
#undef PARTIAL
#define PARTIAL(k_) pa[k_]
                for (k = 0; k < mi->nop; k++)
                    if (mi->op[k].def && !PARTIAL(k)) {
                        int v = mi->op[k].v;
                        PUSH(v, 2 * i + 1, end[v] >= 0 ? end[v] : 2 * i + 1);
                        end[v] = -1;
                    }
                for (k = 0; k < mi->nop; k++)
                    if (mi->op[k].def && PARTIAL(k)) {
                        int v = mi->op[k].v;
                        if (end[v] < 0) {
                            end[v] = 2 * i + 1;
                            LST(v);
                        }
                    }
                for (k = 0; k < mi->nop; k++)
                    if (!mi->op[k].def) {
                        int v = mi->op[k].v;
                        if (end[v] < 0) {
                            if (noshare < 0)
                                noshare = has_mma(mi->text) || !strncmp(mi->text, "LDSM", 4) || !strncmp(mi->text, "ATOM", 4);
                            end[v] = noshare ? 2 * i + 1 : 2 * i;
                            LST(v);
                        }
                    }
                if (mi->guard >= 0 && end[mi->guard] < 0) {
                    end[mi->guard] = 2 * i;
                    LST(mi->guard);
                }
            }
            for (x = 0; x < nl; x++)
                if (end[lst[x]] >= 0) {
                    PUSH(lst[x], 2 * first[b], end[lst[x]]);
                    end[lst[x]] = -1;
                }
        }
#undef PARTIAL
        for (i = 0; i < nsg; i++)
            sg[i].v = map[sg[i].v];
        {
            /* (qsort with cmp_sg where a value is out of the counting sort's ranges: none is) */
            int okr = 1;
            for (i = 0; i < nsg && okr; i++)
                okr = sg[i].v >= 0 && sg[i].v < nv && sg[i].s >= 0 && sg[i].s < npl;
            if (okr)
                sg_sort(sg, nsg, nv, npl);
            else
                qsort(sg, (size_t)nsg, sizeof *sg, cmp_sg);
        }
        for (i = 0; i < nv; i++)
            six[i] = sct[i] = 0;
        for (i = 0, k = 0; i < nsg; i++) {
            if (k && sg[k - 1].v == sg[i].v && sg[i].s <= sg[k - 1].e + 1) {
                if (sg[i].e > sg[k - 1].e)
                    sg[k - 1].e = sg[i].e;
            } else
                sg[k++] = sg[i];
        }
        nsg = k;
        for (i = 0; i < nsg; i++) {
            if (!sct[sg[i].v]) {
                six[sg[i].v] = i;
                ord[nord].v = sg[i].v;
                ord[nord].s = sg[i].s;
                nord++;
            }
            sct[sg[i].v]++;
            len[sg[i].v] += sg[i].e - sg[i].s + 1;
        }
        /* (the cost of a pack: its registers') */
        for (i = 0; i < nv; i++)
            if (map[i] != i)
                cost[map[i]] += cost[i];
        {
            int *pc = (int *)calloc((size_t)npl + 2, sizeof(int));
            free(ra_over);
            free(ra_sg);
            ra_nover = ni;
            ra_over = (unsigned char *)calloc((size_t)ni + 1, 1);
            for (i = 0; i < nsg; i++)
                if (o->vkind[sg[i].v] != PX_R_PRED && RA_CHEAP(sg[i].v) == 1.0) {
                    pc[sg[i].s] += width(o->vkind[sg[i].v]);
                    pc[sg[i].e + 1] -= width(o->vkind[sg[i].v]);
                }
            for (i = 1; i <= npl; i++)
                pc[i] += pc[i - 1];
            {
                /* (within 16 registers of the limit counts as over: the packs want runs of four, and the
                   uniform values that find no uniform register come back - on an RTX PRO 6000 slice ultra's
                   convab was 164 ms with region spilling at 0 or 4 and 151.8 at 16, 153.1 without it.
                   PX_REGIONM=m: m) */
                int mg = getenv("PX_REGIONM") ? atoi(getenv("PX_REGIONM")) : 16;
                for (i = 0; i < ni; i++)
                    ra_over[i] = pc[2 * i] > nreg - mg || pc[2 * i + 1] > nreg - mg;
            }
            ra_nsg = nsg;
            ra_sg = (struct sg *)malloc(((size_t)nsg + 1) * sizeof *ra_sg);
            memcpy(ra_sg, sg, (size_t)nsg * sizeof *sg);
            free(pc);
        }
        if (getenv("PX_PRESSLOG")) {
            /* (how many registers are alive at each place, before any goes to memory: the most, and at
               the statement on line PX_PRESSLOG - or where the most are - which, with the uses counted and
               the length) */
            static int once;
            if (!once) {
                int *pr = (int *)calloc((size_t)npl + 2, sizeof(int)), mx = 0, at = 0, want = atoi(getenv("PX_PRESSLOG")), q, hist[8];
                once = 1;
                memset(hist, 0, sizeof hist);
                for (i = 0; i < nsg; i++)
                    if (o->vkind[sg[i].v] != PX_R_PRED) {
                        pr[sg[i].s] += width(o->vkind[sg[i].v]);
                        pr[sg[i].e + 1] -= width(o->vkind[sg[i].v]);
                    }
                for (i = 1; i <= npl; i++)
                    pr[i] += pr[i - 1];
                for (i = 0; i < npl; i++) {
                    if (pr[i] > mx)
                        mx = pr[i], at = i;
                    if (!(i & 1))
                        hist[pr[i] >= nreg + 40 ? 7 : pr[i] >= nreg + 20 ? 6 : pr[i] >= nreg + 10 ? 5 : pr[i] >= nreg ? 4 : pr[i] >= nreg - 10 ? 3 : pr[i] >= nreg - 30 ? 2 : 1]++;
                }
                if (want > 0)
                    for (i = 0; i < ni; i++)
                        if (o->i[i].stmt >= 0 && o->i[i].stmt < o->f->nst && o->f->st[o->i[i].stmt].line >= want) {
                            at = 2 * i;
                            break;
                        }
                if (getenv("PX_PRESSMAP")) {
                    /* (the stretches over the limit, counting what is not cheap - uniform or from the bank: whether
                       a label or a branch lies inside each) */
                    int *pc = (int *)calloc((size_t)npl + 2, sizeof(int)), a = -1, mxr = 0, nlab = 0, nbr = 0;
                    for (i = 0; i < nsg; i++)
                        if (o->vkind[sg[i].v] != PX_R_PRED && RA_CHEAP(sg[i].v) == 1.0) {
                            pc[sg[i].s] += width(o->vkind[sg[i].v]);
                            pc[sg[i].e + 1] -= width(o->vkind[sg[i].v]);
                        }
                    for (i = 1; i <= npl; i++)
                        pc[i] += pc[i - 1];
                    for (i = 0; i <= npl; i += 2) {
                        int over = i < npl && pc[i] > nreg;
                        if (over) {
                            if (a < 0)
                                a = i, mxr = 0, nlab = 0, nbr = 0;
                            if (pc[i] > mxr)
                                mxr = pc[i];
                            if (i / 2 < ni && o->i[i / 2].label >= 0 && i != a)
                                nlab++;
                            if (i / 2 < ni && o->i[i / 2].target >= 0)
                                nbr++;
                        } else if (a >= 0) {
                            fprintf(stderr, "over: instructions %d-%d (%d), most %d, labels inside %d, branches %d\n", a / 2, i / 2 - 1, (i - a) / 2, mxr, nlab, nbr);
                            a = -1;
                        }
                    }
                    if (getenv("PX_PRESSSPAN")) {
                        int s0 = atoi(getenv("PX_PRESSSPAN")), s1 = atoi(strchr(getenv("PX_PRESSSPAN"), '-') + 1), nl2 = 0, nb2 = 0;
                        for (i = s0; i <= s1 && i < ni; i++) {
                            if (o->i[i].label >= 0 && i != s0) {
                                nl2++;
                                fprintf(stderr, "span: label at %d\n", i);
                            }
                            if (o->i[i].target >= 0)
                                nb2++, fprintf(stderr, "span: branch at %d: %.40s\n", i, o->i[i].text);
                        }
                        fprintf(stderr, "span %d-%d: %d labels, %d branches\n", s0, s1, nl2, nb2);
                    }
                    free(pc);
                }
                fprintf(stderr, "pressure: limit %d, most %d; instructions with < limit-30: %d, -30..-10: %d, -10..0: %d, 0..10 over: %d, 10..20: %d, 20..40: %d, more: %d\n", nreg, mx, hist[1], hist[2],
                        hist[3], hist[4], hist[5], hist[6], hist[7]);
                fprintf(stderr, "at instruction %d (%d alive, line %ld):\n", at / 2, pr[at],
                        at / 2 < ni && o->i[at / 2].stmt >= 0 && o->i[at / 2].stmt < o->f->nst ? o->f->st[o->i[at / 2].stmt].line : -1L);
                for (i = 0; i < nsg; i++)
                    if (sg[i].s <= at && sg[i].e >= at) {
                        int v = sg[i].v, fd = -1, nu_ = 0, nd_ = 0;
                        for (q = 0; q < ni; q++)
                            for (k = 0; k < o->i[q].nop; k++)
                                if (map[o->i[q].op[k].v] == v) {
                                    if (o->i[q].op[k].def) {
                                        nd_++;
                                        if (fd < 0)
                                            fd = q;
                                        if (getenv("PX_PRESSDEFS"))
                                            fprintf(stderr, "    def v%d at %d%s%s def%d: %.40s\n", v, q, o->i[q].guard >= 0 ? " guarded" : "", o->i[q].op[k].half ? " half" : "",
                                                    o->i[q].op[k].def, o->i[q].text);
                                    } else
                                        nu_++;
                                }
                        fprintf(stderr, "  v%d w%d cost %.0f len %d defs %d uses %d seg %d-%d: %.44s\n", v, width(o->vkind[v]), (double)cost[v], (int)len[v], nd_, nu_, sg[i].s / 2,
                                sg[i].e / 2, fd >= 0 ? o->i[fd].text : "");
                    }
                free(pr);
            }
        }
        ord_sort(ord, nord, npl);
        bm_put(occ + W, 0, npl - 1, 1); /* (R1: the stack pointer) */
#define OCC(r_) (occ + (size_t)(r_) * W)
#define DN(v_) (cost[v_] * RA_CHEAP(v_) / ra_lenw((double)(len[v_] > 0 ? len[v_] : 1)))
#define CANT(v_) (o->vkind[v_] == PX_R_PRED || o->vkind[v_] == PX_R_B128 || ((v_) < nns && nospill[v_]))
        for (i = 0; i < 260; i++)
            rlast[i] = -(1 << 20);
        rhi = 0;
        for (i = 0; i < nord && !fail; i++) {
            int v = ord[i].v, kind = o->vkind[v], wd = width(kind), r = -1, j, q, vw0 = 0, vnw = 0;
            g2 = sg + six[v];
            /* (the mask where the stretches are many for the words they span; else the stretches one by one) */
            if (kind != PX_R_PRED && sct[v] > 1 && ((g2[sct[v] - 1].e >> 6) - (g2[0].s >> 6)) < 4 * sct[v])
                vnw = vm_make(vm, g2, sct[v], &vw0);
/* (the bit where v begins first: a register taken there is taken - the most common answer, without the whole test) */
#define VBUSY(r_) ((OCC(r_)[g2[0].s >> 6] >> (g2[0].s & 63) & 1) || (vnw ? vm_any(OCC(r_), vm, vw0, vnw) : sg_any(OCC(r_), g2, sct[v])))
            if (kind == PX_R_PRED) {
                for (j = 0; j < NPRED_USE && r < 0; j++)
                    if (!sg_any(OCC(nreg + j), g2, sct[v]))
                        r = j;
                if (r < 0) {
                    if (getenv("PX_PREDLOG")) { /* (the predicates alive where this one starts: their writers and stretches) */
                        int at_ = ord[i].s, q_, k_, w_;
                        fprintf(stderr, "predlog: %s: v%d at %d: %.60s\n", o->f->name, v, at_ / 2, o->i[at_ / 2].text);
                        for (w_ = 0; w_ < nsg; w_++)
                            if (o->vkind[sg[w_].v] == PX_R_PRED && sg[w_].s <= at_ && sg[w_].e >= at_) {
                                int vv = sg[w_].v, fd_ = -1, nu_ = 0;
                                for (q_ = 0; q_ < ni; q_++)
                                    for (k_ = 0; k_ < o->i[q_].nop; k_++)
                                        if (map[o->i[q_].op[k_].v] == vv) {
                                            if (o->i[q_].op[k_].def && fd_ < 0) fd_ = q_;
                                            if (!o->i[q_].op[k_].def) nu_++;
                                        }
                                for (q_ = 0; q_ < ni; q_++)
                                    if (o->i[q_].guard >= 0 && map[o->i[q_].guard] == vv) nu_++;
                                fprintf(stderr, "predlog:   v%d %d-%d uses %d def %d: %.60s\n", vv, sg[w_].s / 2, sg[w_].e / 2, nu_, fd_, fd_ >= 0 ? o->i[fd_].text : "");
                            }
                    }
                    sprintf(errbuf, "%s: more predicates alive at once than the machine has (at instruction %d of %d)", o->f->name, ord[i].s / 2, ni);
                    *err = errbuf;
                    fail = 2;
                    break;
                }
                for (j = 0; j < sct[v]; j++)
                    bm_put(OCC(nreg + r), g2[j].s, g2[j].e, 1);
                o->phys[v] = r;
                continue;
            }
            {
                int src = map[v] == v && ord[i].s / 2 < ni ? copy_of(&o->i[ord[i].s / 2], v) : -1, step = wd == 1 ? 1 : wd, from = wd == 4 ? 4 : wd == 2 ? 2 : 0, jfrom = from;
                if (src >= 0 && o->phys[src] >= 0 && width(o->vkind[src]) == wd && o->phys[src] + wd <= nreg) {
                    for (q = 0; q < wd && !VBUSY(o->phys[src] + q); q++)
                        ;
                    if (q == wd)
                        r = o->phys[src];
                }
                /* (the register of a source the instruction that makes it reads for the last time, the last one first: an
                   accumulator stays where it was - FFMA c, a, b, c - as ptxas keeps it. Taken lowest free, a matrix product's
                   accumulators walked through the registers, and the quads of its LDS.128 found no aligned room: ssl_heads'
                   FMA GEMM had 82 registers for ptxas's 64, two blocks a multiprocessor for four. PX_NOACCPREF) */
                if (r < 0 && wd == 1 && src < 0 && ord[i].s / 2 < ni && !noaccpref) {
                    const struct px_minsn *dm = &o->i[ord[i].s / 2];
                    for (q = dm->nop; q-- > 0 && r < 0;) {
                        int u = dm->op[q].v, pu;
                        if (dm->op[q].def || u < 0 || dm->op[q].half)
                            continue;
                        u = map[u];
                        if (u == v || width(o->vkind[u]) != 1 || o->vkind[u] == PX_R_PRED)
                            continue;
                        pu = o->phys[u];
                        if (pu >= 2 && pu < nreg && !VBUSY(pu))
                            r = pu;
                    }
                }
                /* Of the registers in use so far that are free for it: the lowest one that nothing has held
                   for ragap places before it begins, or else the one free the longest - a register written
                   again right after its last reader makes the scheduler wait for that reader (a matrix
                   product reads late: it drained, 15 cycles each). PX_RAGAP=0: the lowest free one. */
                if (r < 0 && ragap > 0) {
                    int bj = -1, bg = -1, fsk = -1;
                    for (j = from; j + wd <= rhi && j + wd <= nreg; j += step) {
                        int gp = 1 << 30;
                        /* (the gap first, from rlast alone: a place that could neither end the search nor beat the best
                           so far needs no look at whether it is free - the bitmap test was a fifth of own SASS's time) */
                        for (q = 0; q < wd; q++)
                            if (g2[0].s - rlast[j + q] < gp)
                                gp = g2[0].s - rlast[j + q];
                        if (gp < 2 * ragap && gp <= bg) {
                            if (bg < 0 && fsk < 0)
                                fsk = j;
                            continue;
                        }
                        for (q = 0; q < wd && !VBUSY(j + q); q++)
                            ;
                        if (q < wd)
                            continue;
                        if (gp >= 2 * ragap) {
                            bj = j;
                            break;
                        }
                        if (gp > bg)
                            bg = gp, bj = j;
                    }
                    r = bj;
                    /* (none found: every place before j was looked at and is taken, but those passed over unlooked - the
                       lowest free one is from there on) */
                    if (r < 0)
                        jfrom = fsk >= 0 ? fsk : j;
                }
                for (j = jfrom; j + wd <= nreg && r < 0; j += step) {
                    for (q = 0; q < wd && !VBUSY(j + q); q++)
                        ;
                    if (q == wd)
                        r = j;
                }
                if (r < 0) {
                    /* the place cheapest to clear */
                    int bp = -1;
                    double pd = 0;
#define MEET(u_) ((meet[u_] >> 1) == mst ? (meet[u_] & 1) : ((meet[u_] = mst << 1 | sg_meet(sg + six[u_], sct[u_], g2, sct[v])) & 1))
                    mst++;
                    for (j = from; j + wd <= nreg; j += step) {
                        double d = 0;
                        int bad = j <= 1 && j + wd > 1;
                        for (q = 0; q < wd && !bad; q++)
                            for (x = 0; x < nown[j + q] && !bad; x++) {
                                int u = own[j + q][x];
                                if (!MEET(u))
                                    continue;
                                if (CANT(u))
                                    bad = 1;
                                else if (o->phys[u] == j + q || o->phys[u] < j) /* (once for a wider one) */
                                    d += DN(u);
                            }
                        if (!bad && (bp < 0 || d < pd)) {
                            bp = j;
                            pd = d;
                        }
                    }
                    if (bp < 0 || (!CANT(v) && pd >= DN(v))) {
                        if (CANT(v)) {
                            sprintf(errbuf, "%s: more registers alive at once than the machine has (at instruction %d of %d)", o->f->name, ord[i].s / 2, ni);
                            *err = errbuf;
                            fail = 2;
                            break;
                        }
                        if (nvl == capvl) {
                            capvl = capvl ? 2 * capvl : 64;
                            vl = (int *)realloc(vl, (size_t)capvl * sizeof *vl);
                        }
                        vl[nvl++] = v;
                        continue;
                    }
                    for (q = 0; q < wd; q++)
                        for (x = 0; x < nown[bp + q];) {
                            int u = own[bp + q][x], uw, z;
                            if (!MEET(u)) {
                                x++;
                                continue;
                            }
                            uw = width(o->vkind[u]);
                            for (z = 0; z < uw; z++) {
                                int rr = o->phys[u] + z;
                                for (y = 0; y < sct[u]; y++)
                                    bm_put(OCC(rr), sg[six[u] + y].s, sg[six[u] + y].e, 0);
                                for (y = 0; y < nown[rr]; y++)
                                    if (own[rr][y] == u) {
                                        own[rr][y] = own[rr][--nown[rr]];
                                        break;
                                    }
                            }
                            o->phys[u] = -1;
                            if (nvl == capvl) {
                                capvl = capvl ? 2 * capvl : 64;
                                vl = (int *)realloc(vl, (size_t)capvl * sizeof *vl);
                            }
                            vl[nvl++] = u;
                            x = 0;
                        }
                    r = bp;
                }
                for (q = 0; q < wd; q++) {
                    if (g2[sct[v] - 1].e > rlast[r + q])
                        rlast[r + q] = g2[sct[v] - 1].e;
                    if (r + q + 1 > rhi)
                        rhi = r + q + 1;
                    for (j = 0; j < sct[v]; j++)
                        bm_put(OCC(r + q), g2[j].s, g2[j].e, 1);
                    if (nown[r + q] == cown[r + q]) {
                        cown[r + q] = cown[r + q] ? 2 * cown[r + q] : 16;
                        own[r + q] = (int *)realloc(own[r + q], (size_t)cown[r + q] * sizeof(int));
                    }
                    own[r + q][nown[r + q]++] = v;
                }
                if (r + wd > o->nregs)
                    o->nregs = r + wd;
                o->phys[v] = r;
            }
        }
#undef OCC
#undef VBUSY
#undef DN
#undef CANT
#undef PUSH
#undef LST
#undef MEET
        free(lst);
        for (i = 0; i < nreg; i++)
            free(own[i]);
        free(own);
        free(nown);
        free(ord);
        free(len);
        free(occ);
        free(vm);
        free(map);
        free(end);
        free(sg);
        free(blk);
        free(first);
        free(lab2blk);
        free(in);
        free(lo);
        free(cost);
        free(labpos);
        free(cnd);
        *vict = vl;
        *nvict = nvl;
        if (fail == 2) {
            *nvict = nvl;
            return 0;
        }
        for (i = 0; i < o->npack; i++)
            for (k = 0; k < o->pack[i].n; k++)
                o->phys[o->pack[i].v[k]] = o->phys[o->pack[i].g] >= 0 ? o->phys[o->pack[i].g] + k : -1;
        return nvl == 0;
    }
    /* (a pack is alive while any of its registers is, as the one register that stands for it) */
    for (i = 0; i < o->npack; i++) {
        const struct px_pack *pp = &o->pack[i];
        for (k = 0; k < pp->n; k++)
            if (hi[pp->v[k]] >= 0) {
                EXT(pp->g, lo[pp->v[k]]);
                EXT(pp->g, hi[pp->v[k]]);
                hi[pp->v[k]] = -1;
            }
    }
    ivs = (struct iv *)malloc((size_t)(nv + 1) * sizeof *ivs);
    for (i = 0; i < nv; i++) {
        o->phys[i] = -1;
        if (hi[i] >= 0) {
            ivs[niv].v = i;
            ivs[niv].a = lo[i];
            ivs[niv].b = hi[i];
            niv++;
        }
    }
    qsort(ivs, (size_t)niv, sizeof *ivs, cmp_iv);
    act = (int *)malloc((size_t)(niv + 1) * sizeof(int));
    memset(usedr, 0, sizeof usedr);
    memset(usedp, 0, sizeof usedp);
    usedr[1] = 1; /* (the stack pointer) */
    for (i = 0; i < niv; i++) {
        int v = ivs[i].v, kind = o->vkind[v], r = -1, j;
        /* those that ended before this one begins give their registers back. One that ends at the very
           instruction this begins at may share it only when that instruction reads the one and writes the other,
           which it does when they are not the same register: the instruction reads before it writes. */
        for (j = 0, k = 0; j < nact; j++) {
            int u = ivs[act[j]].v;
            if (ivs[act[j]].b < ivs[i].a || (ivs[act[j]].b == ivs[i].a && may_share(&o->i[ivs[i].a], u, v))) {
                if (o->vkind[u] == PX_R_PRED)
                    usedp[o->phys[u]] = 0;
                else {
                    int q;
                    for (q = 0; q < width(o->vkind[u]); q++)
                        usedr[o->phys[u] + q] = 0;
                }
            } else
                act[k++] = act[j];
        }
        nact = k;
    retry:
        if (kind == PX_R_PRED) {
            for (j = 0; j < NPRED_USE && r < 0; j++)
                if (!usedp[j])
                    r = j;
            if (r >= 0)
                usedp[r] = 1;
        } else if (wide(kind)) {
            int wd = width(kind), q, src = getenv("PX_RA0") ? -1 : copy_of(&o->i[ivs[i].a], v);
            if (wd == 2 && src >= 0 && o->phys[src] >= 0 && width(o->vkind[src]) == 2 && o->phys[src] + 2 <= nreg && !usedr[o->phys[src]] &&
                !usedr[o->phys[src] + 1])
                r = o->phys[src];
            for (j = wd == 4 ? 4 : 2; j + wd <= nreg && r < 0; j += wd) {
                for (q = 0; q < wd && !usedr[j + q]; q++)
                    ;
                if (q == wd)
                    r = j;
            }
            if (r >= 0) {
                for (q = 0; q < wd; q++)
                    usedr[r + q] = 1;
                if (r + wd > o->nregs)
                    o->nregs = r + wd;
            }
        } else {
            /* (a copy of a register that ends here: the same one, and the copy goes) */
            int src = getenv("PX_RA0") ? -1 : copy_of(&o->i[ivs[i].a], v);
            if (src >= 0 && o->phys[src] >= 0 && width(o->vkind[src]) == 1 && o->phys[src] < nreg && !usedr[o->phys[src]])
                r = o->phys[src];
            for (j = 0; j < nreg && r < 0; j++)
                if (!usedr[j])
                    r = j;
            if (r >= 0) {
                usedr[r] = 1;
                if (r + 1 > o->nregs)
                    o->nregs = r + 1;
            }
        }
        if (r < 0) {
            /* None is free. Of the registers alive here that may go to memory (not predicates, not vectors of
               four, not the ones made for a single instruction) the one whose uses are fewest for the length
               it still has goes, this one itself if it is that, and the allocation goes on: all that must go
               are found in one pass. */
            int bj = -1, self;
            double bd = 0;
#define DENS(x) (getenv("PX_RA0") ? -(double)ivs[x].b : cost[ivs[x].v] * RA_CHEAP(ivs[x].v) / (double)(ivs[x].b - ivs[i].a + 1))
            for (j = 0; kind != PX_R_PRED && j < nact; j++) {
                int u = ivs[act[j]].v;
                if (o->vkind[u] == PX_R_PRED || o->vkind[u] == PX_R_B128 || (u < nns && nospill[u]))
                    continue;
                if (bj < 0 || DENS(act[j]) < bd || (DENS(act[j]) == bd && ivs[act[j]].b > ivs[act[bj]].b)) {
                    bj = j;
                    bd = DENS(act[j]);
                }
            }
            if (wide(kind)) {
                /* (a wider one needs registers that follow each other from a multiple of its width: the
                   block that is cheapest to clear) */
                int owner[NREG + 1], p, bp = -1, wd = width(kind), x, y, cant = kind == PX_R_B128 || (v < nns && nospill[v]);
                double pd = 0;
                for (j = 0; j <= NREG; j++)
                    owner[j] = usedr[j] ? -2 : -1;
                for (j = 0; j < nact; j++) {
                    int u = ivs[act[j]].v, q;
                    if (o->vkind[u] == PX_R_PRED)
                        continue;
                    for (q = 0; q < width(o->vkind[u]); q++)
                        owner[o->phys[u] + q] = o->vkind[u] == PX_R_B128 || (u < nns && nospill[u]) ? -2 : j;
                }
                for (p = wd == 4 ? 4 : 2; p + wd <= nreg; p += wd) {
                    double d = 0;
                    for (x = 0; x < wd && owner[p + x] != -2; x++) {
                        for (y = 0; y < x && owner[p + y] != owner[p + x]; y++)
                            ;
                        if (owner[p + x] >= 0 && y == x)
                            d += DENS(act[owner[p + x]]);
                    }
                    if (x == wd && (bp < 0 || d < pd)) {
                        bp = p;
                        pd = d;
                    }
                }
                if (bp >= 0 && (cant || pd <= DENS(i))) {
                    /* (by register: taking one out of the active ones renumbers them) */
                    int uu[4], nu = 0;
                    for (x = 0; x < wd; x++)
                        if (owner[bp + x] >= 0) {
                            int u = ivs[act[owner[bp + x]]].v;
                            for (y = 0; y < nu && uu[y] != u; y++)
                                ;
                            if (y == nu)
                                uu[nu++] = u;
                        }
                    for (x = 0; x < nu; x++) {
                        int q;
                        for (j = 0; j < nact && ivs[act[j]].v != uu[x]; j++)
                            ;
                        if (nvl == capvl) {
                            capvl = capvl ? 2 * capvl : 64;
                            vl = (int *)realloc(vl, (size_t)capvl * sizeof *vl);
                        }
                        vl[nvl++] = uu[x];
                        for (q = 0; q < width(o->vkind[uu[x]]); q++)
                            usedr[o->phys[uu[x]] + q] = 0;
                        o->phys[uu[x]] = -1;
                        act[j] = act[--nact];
                    }
                    goto retry;
                }
                if (bp >= 0)
                    bj = -1; /* (this one itself is the cheapest) */
            }
            self = kind != PX_R_PRED && kind != PX_R_B128 && !(v < nns && nospill[v]) && (bj < 0 || DENS(i) < bd);
            if (bj < 0 && !self) {
                sprintf(errbuf, "%s: more %s alive at once than the machine has (at instruction %d of %d)", o->f->name,
                        kind == PX_R_PRED ? "predicates" : "registers", ivs[i].a, ni);
                *err = errbuf;
                free(blk);
                free(first);
                free(lab2blk);
                free(in);
                free(lo);
                free(ivs);
                free(act);
                free(cost);
                free(labpos);
                free(cnd);
                *vict = vl;
                *nvict = nvl;
                return 0;
            }
            if (nvl == capvl) {
                capvl = capvl ? 2 * capvl : 64;
                vl = (int *)realloc(vl, (size_t)capvl * sizeof *vl);
            }
            if (self) {
                vl[nvl++] = v;
                continue;
            } else {
                int u = ivs[act[bj]].v, q;
                vl[nvl++] = u;
                for (q = 0; q < width(o->vkind[u]); q++)
                    usedr[o->phys[u] + q] = 0;
                o->phys[u] = -1;
                act[bj] = act[--nact];
                goto retry;
            }
        }
        o->phys[v] = r;
        act[nact++] = i;
    }
    free(blk);
    free(first);
    free(lab2blk);
    free(in);
    free(lo);
    free(ivs);
    free(act);
    free(cost);
    free(labpos);
    free(cnd);
    for (i = 0; i < o->npack; i++)
        for (k = 0; k < o->pack[i].n; k++)
            o->phys[o->pack[i].v[k]] = o->phys[o->pack[i].g] >= 0 ? o->phys[o->pack[i].g] + k : -1;
    *vict = vl;
    *nvict = nvl;
    return nvl == 0;
}

static int newvreg(struct px_mfunc *o, int kind, int *capv)
{
    if (o->nv >= *capv) {
        *capv = o->nv * 2 + 256;
        o->vkind = (unsigned char *)realloc(o->vkind, (size_t)*capv);
    }
    o->vkind[o->nv] = (unsigned char)kind;
    return o->nv++;
}

/* Where the threads of a warp come together again. A branch that the threads of a warp take differently leaves
 * them running apart, each group by itself, until something brings them together: slower by the number of
 * groups, and wrong for what a warp does as one (a matrix product, LDSM). So, as ptxas does:
 *
 *      BSSY.RECONVERGENT Bn, after      before the paths part: the threads here are noted in Bn
 *      ...
 *   pad: BSYNC.RECONVERGENT Bn          where they meet: waits for all the threads noted
 *   after:
 *
 * A region is a block b with two ways on, or the head of a loop, and the nearest block j every path from b
 * comes to (its immediate postdominator), when everything between is reached only through b. For a loop the
 * BSSY stands before the head, where the loop is entered. Every way into j from the region goes to the pad
 * instead; regions inside one another take B0, B1, ... (those deeper than NBREG are left out: their threads
 * meet at the next region out). PX_NOSYNC: none of this. */
#define NBREG 8
#define SW(n) (((size_t)(n) + 63) / 64)
#define SBIT(p, i) ((p)[(i) >> 6] >> ((i) & 63) & 1UL)
#define SSET(p, i) ((p)[(i) >> 6] |= 1UL << ((i) & 63))

struct sy {
    struct px_mfunc *o;
    int nb, nr;
    int *bs, *be, *s0, *s1, *lab2blk, *regof;
    int *rb, *rj, *rcyc, *rdepth, *rpad, *rafter, *rpre, *ralive;
    unsigned long *rows; /* of each region: its blocks */
    size_t w;
    struct px_minsn *out;
    int nout, capout;
};

static struct px_minsn *sy_new(struct sy *y, const char *text, int stmt)
{
    struct px_minsn *m;
    if (y->nout == y->capout) {
        y->capout = y->capout ? 2 * y->capout : 1024;
        y->out = (struct px_minsn *)realloc(y->out, (size_t)y->capout * sizeof *y->out);
    }
    m = &y->out[y->nout++];
    memset(m, 0, sizeof *m);
    strcpy(m->text, text);
    m->label = m->target = m->guard = -1;
    m->stmt = stmt;
    return m;
}

/* where a way from block u into block j goes now (x: a region not to be counted, or -1) */
static int sy_dest(const struct sy *y, int u, int j, int x)
{
    int r, best = -1;
    for (r = 0; r < y->nr; r++)
        if (y->ralive[r] && y->rj[r] == j && r != x && SBIT(y->rows + (size_t)r * y->w, u) && (best < 0 || y->rdepth[r] > y->rdepth[best]))
            best = r;
    if (best >= 0)
        return y->rpad[best];
    r = y->regof[j];
    if (r >= 0 && y->ralive[r] && y->rcyc[r] && !SBIT(y->rows + (size_t)r * y->w, u))
        return y->rpre[r];
    return y->o->i[y->bs[j]].label;
}

static void sync_points(struct px_mfunc *o)
{
    struct sy y;
    int ni = o->ni, nb = 0, i, b, r, X, changed, *stack, *cnt, *order, nsame = 0, ndup = 0, *pst = 0, *pl = 0, *lstack = 0;
    unsigned char *inloop = 0;
    unsigned long *dom, *pd, *tmp;
    unsigned char *syu = getenv("PX_SYNCALL") ? 0 : uniform(o);
    size_t w, k;
    if (getenv("PX_NOSYNC") || ni < 2)
        return;
    if (!getenv("PX_NOHEADSPLIT")) {
        /* A loop whose head's block ends in a branch of two ways (an if at the top of the body) would be one region,
           that branch's, and the loop none: the threads leaving the loop at different counts met nowhere (nwc's unary
           gradient, a warp's shuffle after a strided loop over clamped indices). Such a head gets a place of its own
           in front, which takes its label (the loop's entry and its way back): a block that is only the loop's.
           PX_NOHEADSPLIT: as it was. */
        int *lp = (int *)malloc(((size_t)o->nlab + 1) * sizeof(int)), nadd = 0, q;
        unsigned char *split = (unsigned char *)calloc((size_t)ni + 1, 1);
        for (i = 0; i < o->nlab; i++)
            lp[i] = -1;
        for (i = 0; i < ni; i++)
            if (o->i[i].label >= 0 && o->i[i].label < o->nlab)
                lp[o->i[i].label] = i;
        for (i = 0; i < ni; i++) {
            int t = o->i[i].target, p, e;
            if (t < 0 || t >= o->nlab || (p = lp[t]) < 0 || p > i || split[p])
                continue;
            for (e = p; e < ni - 1 && !ends_block(&o->i[e]) && o->i[e + 1].label < 0; e++)
                ;
            if (getenv("PX_SYNCLOG"))
                fprintf(stderr, "sync: loop head %d (back from %d): its block ends at %d, %s (guard %d, target %d, head label %d, text \"%s\")\n", p, i, e, o->i[e].text, o->i[e].guard, o->i[e].target, t, o->i[p].text);
            if (!(o->i[e].target >= 0 && o->i[e].guard >= 0 && o->i[e].target != t && e < i))
                continue;
            if (o->i[p].text[0])
                split[p] = 1, nadd++;
            else if (p < e) /* (the head is a place of its own already: what follows it, a block of its own) */
                o->i[p + 1].label = o->nlab++;
        }
        if (nadd) {
            struct px_minsn *n2 = (struct px_minsn *)malloc((size_t)(ni + nadd) * sizeof *n2);
            for (i = 0, q = 0; i < ni; i++) {
                if (split[i]) {
                    memset(&n2[q], 0, sizeof n2[q]);
                    n2[q].label = o->i[i].label;
                    n2[q].target = n2[q].guard = -1;
                    n2[q].stmt = o->i[i].stmt;
                    q++;
                    n2[q] = o->i[i];
                    n2[q].label = o->nlab++;
                    q++;
                } else
                    n2[q++] = o->i[i];
            }
            free(o->i);
            o->i = n2;
            o->ni = ni = q;
        }
        free(lp);
        free(split);
    }
    memset(&y, 0, sizeof y);
    y.o = o;
    y.bs = (int *)malloc((size_t)ni * sizeof(int));
    y.be = (int *)malloc((size_t)ni * sizeof(int));
    y.lab2blk = (int *)malloc(((size_t)o->nlab + 1) * sizeof(int));
    for (i = 0; i < o->nlab; i++)
        y.lab2blk[i] = -1;
    for (i = 0; i < ni; i++) {
        if (i == 0 || o->i[i].label >= 0 || ends_block(&o->i[i - 1])) {
            if (nb)
                y.be[nb - 1] = i - 1;
            y.bs[nb++] = i;
        }
        if (o->i[i].label >= 0 && o->i[i].label < o->nlab)
            y.lab2blk[o->i[i].label] = nb - 1;
    }
    y.be[nb - 1] = ni - 1;
    y.nb = nb;
    X = nb;
    y.s0 = (int *)malloc((size_t)nb * sizeof(int));
    y.s1 = (int *)malloc((size_t)nb * sizeof(int));
    y.regof = (int *)malloc((size_t)nb * sizeof(int));
    y.rb = (int *)malloc((size_t)nb * 8 * sizeof(int));
    y.rj = y.rb + nb, y.rcyc = y.rb + 2 * nb, y.rdepth = y.rb + 3 * nb, y.rpad = y.rb + 4 * nb, y.rafter = y.rb + 5 * nb;
    y.rpre = y.rb + 6 * nb, y.ralive = y.rb + 7 * nb;
    stack = (int *)malloc((size_t)nb * 3 * sizeof(int));
    cnt = stack + nb, order = stack + 2 * nb;
    y.w = w = SW(nb + 1);
    dom = (unsigned long *)malloc((size_t)(nb + 1) * w * 3 * sizeof *dom);
    pd = dom + (size_t)(nb + 1) * w, tmp = pd + (size_t)(nb + 1) * w;
    y.rows = 0;
    for (b = 0; b < nb; b++) {
        const struct px_minsn *l = &o->i[y.be[b]];
        int nx = b + 1 < nb ? b + 1 : X;
        y.s1[b] = -1;
        y.regof[b] = -1;
        if (l->target >= 0) {
            if (l->target >= o->nlab || y.lab2blk[l->target] < 0)
                goto done;
            y.s0[b] = y.lab2blk[l->target];
            if (l->guard >= 0 || l->fall)
                y.s1[b] = nx;
        } else if (!strcmp(l->text, "EXIT")) {
            y.s0[b] = X;
            if (l->guard >= 0)
                y.s1[b] = nx;
        } else
            y.s0[b] = nx;
        if (y.s1[b] == y.s0[b])
            y.s1[b] = -1;
    }
    /* what every path to a block passes (dom), and every path from it (pd) */
    memset(dom, 0xff, (size_t)(nb + 1) * w * 2 * sizeof *dom);
    memset(dom, 0, w * sizeof *dom);
    SSET(dom, 0);
    memset(pd + (size_t)X * w, 0, w * sizeof *pd);
    SSET(pd + (size_t)X * w, X);
    do {
        changed = 0;
        memset(tmp, 0xff, (size_t)(nb + 1) * w * sizeof *tmp);
        for (b = 0; b < nb; b++) {
            int s[2], q;
            s[0] = y.s0[b], s[1] = y.s1[b];
            for (q = 0; q < 2; q++)
                if (s[q] >= 0)
                    for (k = 0; k < w; k++)
                        tmp[(size_t)s[q] * w + k] &= dom[(size_t)b * w + k];
        }
        for (b = 1; b < nb; b++) {
            SSET(tmp + (size_t)b * w, b);
            if (memcmp(tmp + (size_t)b * w, dom + (size_t)b * w, w * sizeof *dom)) {
                memcpy(dom + (size_t)b * w, tmp + (size_t)b * w, w * sizeof *dom);
                changed = 1;
            }
        }
    } while (changed);
    do {
        changed = 0;
        for (b = nb - 1; b >= 0; b--) {
            unsigned long *t = tmp, *p = pd + (size_t)b * w;
            memcpy(t, pd + (size_t)y.s0[b] * w, w * sizeof *t);
            if (y.s1[b] >= 0)
                for (k = 0; k < w; k++)
                    t[k] &= pd[(size_t)y.s1[b] * w + k];
            SSET(t, b);
            if (memcmp(t, p, w * sizeof *t)) {
                memcpy(p, t, w * sizeof *t);
                changed = 1;
            }
        }
    } while (changed);
    for (b = 0; b <= nb; b++) {
        int c = 0;
        for (i = 0; i <= nb; i++)
            c += (int)SBIT(pd + (size_t)b * w, i);
        cnt[b] = c;
    }
    /* the blocks' predecessors (pst[b] .. pst[b + 1] in pl), for the loops below */
    pst = (int *)calloc((size_t)nb + 2, sizeof(int));
    for (b = 0; b < nb; b++) {
        if (y.s0[b] >= 0 && y.s0[b] < nb)
            pst[y.s0[b] + 1]++;
        if (y.s1[b] >= 0 && y.s1[b] < nb)
            pst[y.s1[b] + 1]++;
    }
    for (b = 0; b < nb; b++)
        pst[b + 1] += pst[b];
    pl = (int *)malloc(((size_t)pst[nb] + 1) * sizeof(int));
    {
        int *fill = (int *)calloc((size_t)nb + 1, sizeof(int));
        for (b = 0; b < nb; b++) {
            if (y.s0[b] >= 0 && y.s0[b] < nb)
                pl[pst[y.s0[b]] + fill[y.s0[b]]++] = b;
            if (y.s1[b] >= 0 && y.s1[b] < nb)
                pl[pst[y.s1[b]] + fill[y.s1[b]]++] = b;
        }
        free(fill);
    }
    inloop = (unsigned char *)malloc((size_t)nb + 1);
    lstack = (int *)malloc(((size_t)nb + 1) * sizeof(int));
    /* the regions */
    y.rows = (unsigned long *)calloc((size_t)nb * w + 1, sizeof *y.rows);
    for (b = 0; b < nb; b++) {
        const struct px_minsn *l = &o->i[y.be[b]];
        unsigned long *row = y.rows + (size_t)y.nr * w;
        int j = -1, sp = 0, cyc = 0, ok = 1, two = y.s1[b] >= 0 && strncmp(l->text, "WARPSYNC", 8), head = 0, q2;
        if (!two && o->i[y.bs[b]].label < 0)
            continue;
        /* A loop's head (a block a later one it dominates branches back to): its threads meet where the loop is left,
           the nearest block every path from the head comes to that is not in the loop - not the nearest of all, which
           is in the body when the body is more than one block (the threads of a strided loop that leave it at
           different counts met nowhere, and a warp's shuffle after it read lanes still in it). PX_NOLOOPJOIN: the
           nearest of all, as it was. */
        if (!getenv("PX_NOLOOPJOIN")) {
            int lsp = 0;
            memset(inloop, 0, (size_t)nb + 1);
            for (q2 = pst[b]; q2 < pst[b + 1]; q2++) {
                int u = pl[q2];
                if (SBIT(dom + (size_t)u * w, b) && !inloop[u])
                    inloop[u] = 1, lstack[lsp++] = u, head = 1;
            }
            inloop[b] = 1;
            while (lsp) {
                int u = lstack[--lsp];
                if (u == b)
                    continue;
                for (q2 = pst[u]; q2 < pst[u + 1]; q2++)
                    if (!inloop[pl[q2]])
                        inloop[pl[q2]] = 1, lstack[lsp++] = pl[q2];
            }
        }
        for (i = 0; i < nb; i++)
            if (i != b && SBIT(pd + (size_t)b * w, i) && (head ? !inloop[i] && (j < 0 || cnt[i] > cnt[j]) : cnt[i] == cnt[b] - 1))
                j = i;
        if (j >= 0 && o->i[y.bs[j]].label < 0 && !getenv("PX_NOJOINLABEL")) {
            /* (a join that nothing branches to - the way out of a loop that falls through - is given a label: its
               threads met nowhere, and a shuffle after a loop the lanes leave at different counts read lanes still
               in it - nwc's pooling gradient, a warp's sum after a strided loop. PX_NOJOINLABEL: as it was) */
            int nl = o->nlab++;
            o->i[y.bs[j]].label = nl;
            y.lab2blk = (int *)realloc(y.lab2blk, ((size_t)o->nlab + 1) * sizeof(int));
            y.lab2blk[nl] = j;
        }
        if (j < 0 || o->i[y.bs[j]].label < 0) {
            if ((two || (getenv("PX_SYNCLOG") && atoi(getenv("PX_SYNCLOG")) > 1)) && getenv("PX_SYNCLOG"))
                fprintf(stderr, "sync: block %d (statement %d, %s): %s\n", b, l->stmt, l->text, j < 0 ? "no block all its paths come to" : "its join has no label");
            continue;
        }
        memset(row, 0, w * sizeof *row);
        SSET(row, b);
        stack[sp++] = b;
        while (sp && ok) {
            int u = stack[--sp], s[2], q;
            s[0] = y.s0[u], s[1] = y.s1[u];
            for (q = 0; q < 2 && ok; q++) {
                int v = s[q];
                if (v < 0 || v == j)
                    continue;
                if (v == b) {
                    cyc = 1;
                    continue;
                }
                if (v == X || !SBIT(dom + (size_t)v * w, b))
                    ok = 0;
                else if (!SBIT(row, v)) {
                    SSET(row, v);
                    stack[sp++] = v;
                }
            }
        }
        if (!ok || (!two && !cyc) || (cyc && o->i[y.bs[b]].label < 0)) {
            if ((two || (getenv("PX_SYNCLOG") && atoi(getenv("PX_SYNCLOG")) > 1)) && getenv("PX_SYNCLOG"))
                fprintf(stderr, "sync: block %d (statement %d, %s): between it and block %d something is reached from elsewhere\n", b, l->stmt, l->text, j);
            continue;
        }
        /* (a branch on what is the same in every thread parts nobody: no region of its own. The predicate is
           such if its last write in the block, or its one write, only computes from registers that hold one
           value in every thread at all times. PX_SYNCALL: a region all the same) */
        if (two && !cyc && l->guard >= 0 && syu) {
            int g = l->guard, same = 0, q, x;
            for (q = y.be[b] - 1; q >= y.bs[b]; q--) {
                const struct px_minsn *d = &o->i[q];
                int wr = 0;
                for (x = 0; x < d->nop; x++)
                    if (d->op[x].def && d->op[x].v == g)
                        wr = 1;
                if (!wr)
                    continue;
                same = ur_pure(d) && d->op[0].v == g;
                for (x = 1; x < d->nop && same; x++)
                    if (d->op[x].def || !syu[d->op[x].v])
                        same = 0;
                break;
            }
            if (q < y.bs[b])
                same = syu[g];
            if (same) {
                nsame++;
                continue;
            }
        }
        y.regof[b] = y.nr;
        y.rb[y.nr] = b;
        y.rj[y.nr] = j;
        y.rcyc[y.nr] = cyc;
        y.nr++;
    }
    if (getenv("PX_SYNCLOG"))
        fprintf(stderr, "sync: %d regions, %d branches on what is the same in every thread\n", y.nr, nsame);
    if (!y.nr)
        goto done;
    /* A region inside another that ends where it ends needs no BSSY of its own: its threads meet at the
       outer one's BSYNC, which is the same place (PX_SYNCDUP: each has its own - 241 regions in the fp4
       wgrad kernel where ptxas has 87, and a chain of BSYNC at many a join). */
    for (r = 0; r < y.nr; r++) {
        int a;
        y.ralive[r] = 1;
        for (a = 0; a < y.nr && !getenv("PX_SYNCDUP"); a++)
            if (a != r && y.rj[a] == y.rj[r] && SBIT(y.rows + (size_t)a * w, y.rb[r]) && (!SBIT(y.rows + (size_t)r * w, y.rb[a]) || a < r)) {
                y.ralive[r] = 0;
                ndup++;
                break;
            }
    }
    if (getenv("PX_SYNCLOG"))
        fprintf(stderr, "sync: %d regions end where one around them ends\n", ndup);
    for (r = 0; r < y.nr; r++) {
        int a, d = 0;
        if (!y.ralive[r]) {
            y.rdepth[r] = 0;
            y.rpad[r] = y.rafter[r] = y.rpre[r] = -1;
            continue;
        }
        for (a = 0; a < y.nr; a++)
            d += a != r && y.ralive[a] && SBIT(y.rows + (size_t)a * w, y.rb[r]);
        y.rdepth[r] = d;
        y.ralive[r] = d < NBREG;
        y.rpad[r] = o->nlab++;
        y.rafter[r] = o->nlab++;
        y.rpre[r] = o->nlab++;
    }
    /* the instructions again */
    for (b = 0; b < nb; b++) {
        char line[80];
        int no = 0, j = b, lab = o->i[y.bs[b]].label, q;
        for (r = 0; r < y.nr; r++)
            if (y.ralive[r] && y.rj[r] == j) {
                /* (the pads of this block, the deepest region's first) */
                for (q = no++; q > 0 && y.rdepth[order[q - 1]] < y.rdepth[r]; q--)
                    order[q] = order[q - 1];
                order[q] = r;
            }
        r = y.regof[b];
        if (no || (r >= 0 && y.ralive[r] && y.rcyc[r])) {
            int pre = r >= 0 && y.ralive[r] && y.rcyc[r], first = no ? y.rpad[order[0]] : y.rpre[r];
            if (b > 0 && (y.s0[b - 1] == b || y.s1[b - 1] == b)) {
                const struct px_minsn *pl = &o->i[y.be[b - 1]];
                int falls = !(pl->target >= 0 && pl->guard < 0 && !pl->fall) && !(!strcmp(pl->text, "EXIT") && pl->guard < 0);
                int d = sy_dest(&y, b - 1, b, -1);
                if (falls && d != first)
                    sy_new(&y, "BRA", o->i[y.bs[b]].stmt)->target = d;
            }
            for (q = 0; q < no; q++) {
                int x = order[q], d = sy_dest(&y, y.rb[x], j, x), next = q + 1 < no ? y.rpad[order[q + 1]] : pre ? y.rpre[r] : lab;
                sy_new(&y, "", o->i[y.bs[b]].stmt)->label = y.rpad[x];
                sprintf(line, "BSYNC.RECONVERGENT B%d", y.rdepth[x]);
                sy_new(&y, line, o->i[y.bs[b]].stmt);
                sy_new(&y, "", o->i[y.bs[b]].stmt)->label = y.rafter[x];
                if (d != next)
                    sy_new(&y, "BRA", o->i[y.bs[b]].stmt)->target = d;
            }
            if (pre) {
                struct px_minsn *m;
                sy_new(&y, "", o->i[y.bs[b]].stmt)->label = y.rpre[r];
                sprintf(line, "BSSY.RECONVERGENT B%d,", y.rdepth[r]);
                m = sy_new(&y, line, o->i[y.bs[b]].stmt);
                m->target = y.rafter[r];
                m->fall = 1;
            }
        }
        for (i = y.bs[b]; i <= y.be[b]; i++) {
            struct px_minsn *m;
            if (i == y.be[b] && r >= 0 && y.ralive[r] && !y.rcyc[r]) {
                sprintf(line, "BSSY.RECONVERGENT B%d,", y.rdepth[r]);
                m = sy_new(&y, line, o->i[i].stmt);
                m->target = y.rafter[r];
                m->fall = 1;
            }
            m = sy_new(&y, "", 0);
            *m = o->i[i];
            if (m->target >= 0 && strncmp(m->text, "WARPSYNC", 8))
                m->target = sy_dest(&y, b, y.lab2blk[m->target], -1);
        }
    }
    free(o->i);
    o->i = y.out;
    o->ni = y.nout;
done:
    free(y.bs);
    free(y.be);
    free(y.lab2blk);
    free(y.s0);
    free(y.s1);
    free(y.regof);
    free(y.rb);
    free(stack);
    free(pst), free(pl), free(inloop), free(lstack);
    free(dom);
    free(y.rows);
    free(syu);
}

static void ra_check(const struct px_mfunc *o);
/* A value in the frame that a loop only reads is loaded once in front of the loop, into a machine register
   the loop does not touch, and the loop's own loads of it are copies from there: what reads a load from
   the frame waits some 150 cycles for it, and the registers run short elsewhere than in the loop (the fp4
   wgrad kernel's innermost loop loaded 20 values each time round, and has 28 registers it never names).
   After the registers are given. A loop: the blocks from which a branch back to an earlier label is
   reached without passing that label, entered there only; the largest first, so that a value is loaded as
   seldom as can be. (PX_NOHOIST; PX_HOISTLOG; PX_HOISTMAX: so many values at most, to find one that
   goes wrong.) */
struct ra_ho {
    int hb, t, r, n; /* the loop's first block, the register (virtual, machine), how many loads it serves */
    long off, sz;
};

static int ho_ldl(const struct px_minsn *mi, const char *what, long *off, long *sz)
{
    const char *m;
    if (strncmp(mi->text, what, 3) || !(m = strstr(mi->text, "[R1")) || (m[3] != '+' && m[3] != ']'))
        return 0;
    *off = m[3] == '+' ? strtol(m + 4, 0, 16) : 0;
    *sz = mi->text[3] == '.' ? (!strncmp(mi->text + 3, ".64", 3) ? 8 : -1) : 4;
    return *sz > 0 && *off < LDC_BASE;
}

struct ho_it {
    int at, cls; /* in front of instruction at (0), with the loop's loads there (1) or apart (2), or behind the function for the branch at (3) */
    struct px_minsn m;
};

static struct px_minsn *ho_item(struct ho_it **it, int *nit, int *capit, int at, int cls, const char *op, long off, int v, int def, int stmt)
{
    struct px_minsn *m;
    if (*nit >= *capit) {
        *capit = *capit * 2 + 64;
        *it = (struct ho_it *)realloc(*it, (size_t)*capit * sizeof **it);
    }
    (*it)[*nit].at = at;
    (*it)[*nit].cls = cls;
    m = &(*it)[(*nit)++].m;
    memset(m, 0, sizeof *m);
    if (!strncmp(op, "LDL", 3)) {
        if (off)
            sprintf(m->text, "%s \1%d, [R1+0x%lx]", op, 0, off);
        else
            sprintf(m->text, "%s \1%d, [R1]", op, 0);
    } else if (off)
        sprintf(m->text, "%s [R1+0x%lx], \1%d", op, off, 0);
    else
        sprintf(m->text, "%s [R1], \1%d", op, 0);
    m->op[0].v = v;
    m->op[0].def = (unsigned char)def;
    m->nop = 1;
    m->guard = m->target = m->label = -1;
    m->stmt = stmt;
    return m;
}

static void ra_hoist(struct px_mfunc *o, int *capv, long *top)
{
    enum { NR = 256, RW = NR / 32 };
    int ni = o->ni, nb = 0, i, j, k, b, ch, nho = 0, capho = 0, nl = 0, nreg = reg_limit(o->f), ntot = 0;
    int maxho = getenv("PX_HOISTMAX") ? atoi(getenv("PX_HOISTMAX")) : 1 << 30;
    int *blk, *first, *last, *lab2blk, *labpos, *p0, *pl, *loops, *stk, *repl, *rhalf, *newlab, *lord, DW, jj, endok;
    unsigned *in, *out, *gen, *kill, *ref, any[RW], resv[RW], *dom, *lbody;
    unsigned char *body, *ool;
    struct ra_ho *ho = 0;
    struct px_minsn *w;
    struct ho_it *it = 0;
    int nit = 0, capit = 0, *stublab, nstub = 0, evmax = getenv("PX_NOEVICT") ? 0 : getenv("PX_EVICTMAX") ? atoi(getenv("PX_EVICTMAX")) : 24, nevtot = 0;
    if (getenv("PX_NOHOIST") || ni < 8)
        return;
    for (i = 0; i < ni && strncmp(o->i[i].text, "LDL", 3); i++)
        ;
    if (i == ni)
        return;
    blk = (int *)malloc(((size_t)ni + 1) * sizeof(int));
    for (i = 0; i < ni; i++) {
        if (i && (o->i[i].label >= 0 || ends_block(&o->i[i - 1])))
            nb++;
        blk[i] = nb;
    }
    nb++;
    first = (int *)malloc(((size_t)2 * nb + 2) * sizeof(int));
    last = first + nb + 1;
    lab2blk = (int *)malloc(((size_t)2 * o->nlab + 2) * sizeof(int));
    labpos = lab2blk + o->nlab + 1;
    for (i = 0; i < o->nlab; i++)
        lab2blk[i] = labpos[i] = -1;
    for (i = 0; i < ni; i++) {
        if (!i || blk[i] != blk[i - 1])
            first[blk[i]] = i;
        last[blk[i]] = i;
        if (o->i[i].label >= 0 && o->i[i].label < o->nlab) {
            lab2blk[o->i[i].label] = blk[i];
            labpos[o->i[i].label] = i;
        }
    }
    /* which machine registers each block names, reads before it writes them, and writes whole */
    in = (unsigned *)calloc(((size_t)5 * nb + 1) * RW, sizeof(unsigned));
    out = in + (size_t)nb * RW, gen = out + (size_t)nb * RW, kill = gen + (size_t)nb * RW, ref = kill + (size_t)nb * RW;
    memset(any, 0, sizeof any);
    memset(resv, 0, sizeof resv);
    resv[0] |= 3; /* (R0 and R1: the frame is at R1) */
#define HO_BIT(set, r) ((set)[(r) >> 5] >> ((r) & 31) & 1)
#define HO_SET(set, r) ((set)[(r) >> 5] |= 1u << ((r) & 31))
    for (i = 0; i < ni; i++) {
        const struct px_minsn *mi = &o->i[i];
        unsigned *g = gen + (size_t)blk[i] * RW, *kl = kill + (size_t)blk[i] * RW, *rf = ref + (size_t)blk[i] * RW;
        const char *q;
        int pass;
        /* (a register written as such in the text is nobody's) */
        for (q = mi->text; *q; q++)
            if (*q == 'R' && q[1] >= '0' && q[1] <= '9' && (q == mi->text || !(q[-1] >= 'A' && q[-1] <= 'Z'))) {
                int r = atoi(q + 1);
                if (r >= 0 && r < NR)
                    HO_SET(resv, r);
            }
        for (pass = 0; pass < 2; pass++)
            for (k = 0; k < mi->nop; k++) {
                int v = mi->op[k].v, kd = o->vkind[v], wd = width(kd), r, df = mi->op[k].def;
                if (kd == PX_R_PRED || o->phys[v] < 0)
                    continue;
                for (r = o->phys[v]; r < o->phys[v] + wd && r < NR; r++) {
                    /* (which of a wide one's registers a write is of: the upper for its upper half, the
                       lower for a MOV of 32 bits, else both - as the frame's stores take it; all four of
                       128 bits count as read) */
                    int wr = df && (wd == 1 || (wd == 2 && (mi->op[k].half ? r == o->phys[v] + 1 : strncmp(mi->text, "MOV \1", 5) ? 1 : r == o->phys[v])));
                    int whole = wr && (df == 4 || (df == 1 && mi->guard < 0));
                    if (!pass) {
                        HO_SET(rf, r);
                        HO_SET(any, r);
                        if ((!df || wd > 2 || (wr && !whole)) && !HO_BIT(kl, r))
                            HO_SET(g, r);
                    } else if (whole)
                        HO_SET(kl, r);
                }
            }
    }
    do {
        ch = 0;
        for (b = nb; b-- > 0;) {
            const struct px_minsn *mi = &o->i[last[b]];
            int bssy = !strncmp(mi->text, "BSSY", 4);
            int uncond = !bssy && ends_block(mi) && mi->guard < 0 && !mi->fall;
            int t = !bssy && mi->target >= 0 && mi->target < o->nlab ? lab2blk[mi->target] : -1;
            for (k = 0; k < RW; k++) {
                unsigned x = 0;
                if (!uncond && b + 1 < nb)
                    x |= in[(size_t)(b + 1) * RW + k];
                if (t >= 0)
                    x |= in[(size_t)t * RW + k];
                out[(size_t)b * RW + k] |= x;
                x = gen[(size_t)b * RW + k] | (out[(size_t)b * RW + k] & ~kill[(size_t)b * RW + k]);
                if (x != in[(size_t)b * RW + k]) {
                    in[(size_t)b * RW + k] = x;
                    ch = 1;
                }
            }
        }
    } while (ch);
    /* who comes before each block: p0[b] .. p0[b + 1] in pl */
    p0 = (int *)calloc((size_t)3 * nb + 4, sizeof(int));
    pl = p0 + nb + 2;
    for (k = 0; k < 2; k++) {
        for (b = 0; b < nb; b++) {
            const struct px_minsn *mi = &o->i[last[b]];
            int bssy = !strncmp(mi->text, "BSSY", 4);
            int uncond = !bssy && ends_block(mi) && mi->guard < 0 && !mi->fall;
            int t = !bssy && mi->target >= 0 && mi->target < o->nlab ? lab2blk[mi->target] : -1;
            if (!uncond && b + 1 < nb) {
                if (k)
                    pl[p0[b + 1]++] = b;
                else
                    p0[b + 1]++;
            }
            if (t >= 0 && !(t == b + 1 && !uncond)) {
                if (k)
                    pl[p0[t]++] = b;
                else
                    p0[t]++;
            }
        }
        if (!k) {
            int a = 0;
            for (b = 0; b <= nb; b++) {
                int c = p0[b];
                p0[b] = a;
                a += c;
            }
        } else {
            for (b = nb; b > 0; b--)
                p0[b] = p0[b - 1];
            p0[0] = 0;
        }
    }
    /* dom: the blocks that every way to a block passes (a bit for each, DW words a block) */
    DW = (nb + 31) / 32;
    dom = (unsigned *)malloc(((size_t)nb + 1) * (size_t)DW * sizeof(unsigned));
    memset(dom, 0xff, ((size_t)nb + 1) * (size_t)DW * sizeof(unsigned));
    memset(dom, 0, (size_t)DW * sizeof(unsigned));
    dom[0] = 1;
    do {
        unsigned *t = dom + (size_t)nb * DW;
        ch = 0;
        for (b = 1; b < nb; b++) {
            if (p0[b] == p0[b + 1])
                continue;
            memset(t, 0xff, (size_t)DW * sizeof(unsigned));
            for (k = p0[b]; k < p0[b + 1]; k++)
                for (i = 0; i < DW; i++)
                    t[i] &= dom[(size_t)pl[k] * DW + i];
            t[b >> 5] |= 1u << (b & 31);
            if (memcmp(t, dom + (size_t)b * DW, (size_t)DW * sizeof(unsigned))) {
                memcpy(dom + (size_t)b * DW, t, (size_t)DW * sizeof(unsigned));
                ch = 1;
            }
        }
    } while (ch);
#define HO_DOM(b_, h_) (dom[(size_t)(b_) * DW + ((h_) >> 5)] >> ((h_) & 31) & 1)
    /* the loops: a block that one it comes before of all ways branches back to, and the blocks from which
       that branch is reached without passing it; those with the fewest blocks first, so that the registers
       go to what runs most often (what such a loop loads in front of itself, the loop around it may load
       in front of itself in turn) */
    loops = (int *)malloc(((size_t)3 * nb + 3) * sizeof(int));
    stk = loops + 2 * nb + 2;
    lbody = 0;
    for (b = 1; b < nb; b++) {
        int isl = 0;
        for (k = p0[b]; k < p0[b + 1] && !isl; k++)
            if (p0[pl[k]] != p0[pl[k] + 1] || pl[k] == 0)
                isl = HO_DOM(pl[k], b);
        if (isl) {
            loops[2 * nl] = b;
            loops[2 * nl + 1] = 0;
            nl++;
        }
    }
    lbody = (unsigned *)calloc((size_t)nl * (size_t)DW + 1, sizeof(unsigned));
    for (j = 0; j < nl; j++) {
        unsigned *lb = lbody + (size_t)j * DW;
        int hb = loops[2 * j], ns = 0, cnt = 1;
        lb[hb >> 5] |= 1u << (hb & 31);
        for (k = p0[hb]; k < p0[hb + 1]; k++)
            if ((p0[pl[k]] != p0[pl[k] + 1] || pl[k] == 0) && HO_DOM(pl[k], hb) && !(lb[pl[k] >> 5] >> (pl[k] & 31) & 1)) {
                lb[pl[k] >> 5] |= 1u << (pl[k] & 31);
                stk[ns++] = pl[k];
                cnt++;
            }
        while (ns) {
            b = stk[--ns];
            for (k = p0[b]; k < p0[b + 1]; k++)
                if (!(lb[pl[k] >> 5] >> (pl[k] & 31) & 1)) {
                    lb[pl[k] >> 5] |= 1u << (pl[k] & 31);
                    stk[ns++] = pl[k];
                    cnt++;
                }
        }
        loops[2 * j + 1] = cnt;
    }
    /* (insertion sort: few loops; lord: the order) */
    lord = (int *)malloc(((size_t)nl + 1) * sizeof(int));
    for (i = 0; i < nl; i++) {
        for (j = i; j > 0 && loops[2 * lord[j - 1] + 1] > loops[2 * i + 1]; j--)
            lord[j] = lord[j - 1];
        lord[j] = i;
    }
    ool = (unsigned char *)calloc((size_t)ni + 1, 1);
    endok = ni > 0 && ends_block(&o->i[ni - 1]) && o->i[ni - 1].guard < 0 && !o->i[ni - 1].fall && strncmp(o->i[ni - 1].text, "BSSY", 4);
    body = (unsigned char *)malloc((size_t)nb + 1);
    repl = (int *)malloc(((size_t)3 * ni + 3) * sizeof(int));
    rhalf = repl + ni + 1;
    newlab = rhalf + ni + 1;
    stublab = (int *)malloc(((size_t)ni + 1) * sizeof(int));
    for (i = 0; i < ni; i++) {
        repl[i] = newlab[i] = stublab[i] = -1;
        rhalf[i] = 0;
    }
    for (jj = 0; jj < nl && ntot < maxho; jj++) {
        int hb, ok = 1, nf = 0, ho0 = nho, far = 0, hl, evok = evmax > 0, nev = 0, evr[64], nevb = 0;
        unsigned fr[RW], rfb[RW], rfo[RW], evb[RW];
        long coff[64], csz[64];
        int ccnt[64], ncand = 0;
        j = lord[jj];
        hb = loops[2 * j];
        hl = o->i[first[hb]].label;
        for (b = 0; b < nb; b++)
            body[b] = (unsigned char)(lbody[(size_t)j * DW + (b >> 5)] >> (b & 31) & 1);
        if (body[0])
            ok = 0;
        /* (what comes to its first block from outside: by running into it, or by a branch that can be
           sent to the loads) */
        for (k = p0[hb]; k < p0[hb + 1] && ok; k++)
            if (!body[pl[k]]) {
                const struct px_minsn *mi = &o->i[last[pl[k]]];
                if (mi->target >= 0 && mi->target == hl && strcmp(mi->text, "BRA"))
                    ok = 0;
            }
        /* (where the block before it is the loop's own and runs into it, the loads stand apart, behind
           the function's last instruction, with a branch to the loop) */
        if (ok && body[hb - 1]) {
            const struct px_minsn *mi = &o->i[last[hb - 1]];
            if (!(ends_block(mi) && mi->guard < 0 && !mi->fall && strncmp(mi->text, "BSSY", 4))) {
                far = 1;
                if (hl < 0 || !endok)
                    ok = 0;
            }
        }
        if (getenv("PX_HOISTLOG") && getenv("PX_HOISTLOG")[0] == '2') {
            int nbb = 0, nld = 0, nst = 0;
            for (b = 0; b < nb; b++)
                if (body[b]) {
                    nbb++;
                    for (i = first[b]; i <= last[b]; i++)
                        nld += !strncmp(o->i[i].text, "LDL", 3), nst += !strncmp(o->i[i].text, "STL", 3);
                }
            fprintf(stderr, "hoist: loop at %d: %d blocks, %d loads, %d stores%s%s\n", first[hb], nbb, nld, nst, ok ? "" : ": no place for the loads", far ? " (apart)" : "");
        }
        if (!ok)
            continue;
        /* the registers it does not name and that hold nothing where it begins; not those taken for a
           loop around it */
        memset(rfb, 0, sizeof rfb);
        memset(rfo, 0, sizeof rfo);
        for (b = 0; b < nb; b++)
            if (body[b])
                for (k = 0; k < RW; k++) {
                    rfb[k] |= ref[(size_t)b * RW + k] | in[(size_t)b * RW + k] | out[(size_t)b * RW + k];
                    rfo[k] |= ref[(size_t)b * RW + k];
                }
        /* Those that hold something the loop does not name can be had too: stored in front of the loop
           and loaded where it is left - where every way out is by running on or by a BRA, which then goes
           by loads put behind the function's last instruction. (PX_NOEVICT; PX_EVICTMAX: so many a loop.) */
        for (b = 0; b < nb && evok; b++)
            if (body[b]) {
                const struct px_minsn *mi = &o->i[last[b]];
                int bssy = !strncmp(mi->text, "BSSY", 4);
                int t = !bssy && mi->target >= 0 && mi->target < o->nlab ? lab2blk[mi->target] : -1;
                if (t >= 0 && !body[t] && (strcmp(mi->text, "BRA") || !endok)) {
                    evok = 0;
                    if (getenv("PX_HOISTLOG") && getenv("PX_HOISTLOG")[0] == '2')
                        fprintf(stderr, "hoist:   a way out that is no BRA: %.30s (the function ends %s)\n", mi->text, endok ? "with a branch" : "running on");
                }
            }
        for (k = 0; k < RW; k++) {
            fr[k] = any[k] & ~rfb[k] & ~resv[k];
            evb[k] = evok ? any[k] & ~rfo[k] & ~resv[k] & ~fr[k] : 0;
        }
        for (i = 2; i < NR && i < nreg; i++) {
            nf += HO_BIT(fr, i);
            nevb += HO_BIT(evb, i);
        }
        if (getenv("PX_HOISTLOG") && getenv("PX_HOISTLOG")[0] == '2')
            fprintf(stderr, "hoist:   %d registers free, %d hold what the loop does not name\n", nf, nevb);
        if (!nf && !nevb)
            continue;
        /* what it loads and never stores */
        for (b = 0; b < nb; b++) {
            if (!body[b])
                continue;
            for (i = first[b]; i <= last[b]; i++) {
                long off, sz;
                if (repl[i] >= 0 || !ho_ldl(&o->i[i], "LDL", &off, &sz) || o->i[i].nop != 1)
                    continue;
                for (k = 0; k < ncand && !(coff[k] == off && csz[k] == sz); k++)
                    ;
                if (k == ncand) {
                    if (ncand == 64)
                        continue;
                    coff[k] = off, csz[k] = sz, ccnt[k] = 0;
                    ncand++;
                }
                ccnt[k]++;
            }
        }
        for (b = 0; b < nb && ncand; b++) {
            if (!body[b])
                continue;
            for (i = first[b]; i <= last[b]; i++) {
                long off, sz;
                if (!strncmp(o->i[i].text, "STL", 3)) {
                    if (!ho_ldl(&o->i[i], "STL", &off, &sz)) {
                        ncand = 0; /* (a store that cannot be read: nothing is known) */
                        break;
                    }
                    for (k = 0; k < ncand; k++)
                        if (off < coff[k] + csz[k] && off + sz > coff[k])
                            ccnt[k] = 0;
                }
            }
        }
        /* (the wide ones first, then by how many loads) */
        for (;;) {
            int best = -1, r = -1, t, half;
            for (k = 0; k < ncand; k++)
                if (ccnt[k] > 0 && (best < 0 || csz[k] > csz[best] || (csz[k] == csz[best] && ccnt[k] > ccnt[best])))
                    best = k;
            if (best < 0 || ntot >= maxho)
                break;
            ccnt[best] = -ccnt[best];
#define HO_AV(i_) (HO_BIT(fr, i_) || HO_BIT(evb, i_))
            if (csz[best] == 8) {
                int bc = 3;
                for (i = (nreg < NR ? nreg : NR) - 2; i >= 2; i--)
                    if (!(i & 1) && HO_AV(i) && HO_AV(i + 1)) {
                        int c = !HO_BIT(fr, i) + !HO_BIT(fr, i + 1);
                        if (c < bc) {
                            bc = c;
                            r = i;
                        }
                    }
            } else {
                /* (one whose neighbour is not free first: the pairs stay for the wide) */
                for (i = (nreg < NR ? nreg : NR) - 1; i >= 2 && r < 0; i--)
                    if (HO_BIT(fr, i) && !HO_BIT(fr, i ^ 1))
                        r = i;
                for (i = (nreg < NR ? nreg : NR) - 1; i >= 2 && r < 0; i--)
                    if (HO_BIT(fr, i))
                        r = i;
                for (i = (nreg < NR ? nreg : NR) - 1; i >= 2 && r < 0; i--)
                    if (HO_BIT(evb, i))
                        r = i;
            }
#undef HO_AV
            if (r < 0)
                continue;
            {
                int q, c = 0;
                for (q = r; q < r + csz[best] / 4; q++)
                    c += !HO_BIT(fr, q);
                if (nev + c > evmax || nev + c > 64)
                    continue;
                for (q = r; q < r + csz[best] / 4; q++) {
                    if (!HO_BIT(fr, q))
                        evr[nev++] = q;
                    fr[q >> 5] &= ~(1u << (q & 31));
                    evb[q >> 5] &= ~(1u << (q & 31));
                }
            }
            t = newvreg(o, csz[best] == 8 ? PX_R_B64 : PX_R_B32, capv);
            o->phys = (int *)realloc(o->phys, ((size_t)o->nv + 1) * sizeof(int));
            o->phys[t] = r;
            if (nho >= capho) {
                capho = capho * 2 + 16;
                ho = (struct ra_ho *)realloc(ho, (size_t)capho * sizeof *ho);
            }
            ho[nho].hb = hb;
            ho[nho].t = t;
            ho[nho].r = r;
            ho[nho].off = coff[best];
            ho[nho].sz = csz[best];
            ho[nho].n = 0;
            /* the loop's loads of it, and of its halves */
            for (b = 0; b < nb; b++) {
                if (!body[b])
                    continue;
                for (i = first[b]; i <= last[b]; i++) {
                    long off, sz;
                    if (repl[i] >= 0 || !ho_ldl(&o->i[i], "LDL", &off, &sz) || o->i[i].nop != 1)
                        continue;
                    if (off == coff[best] && sz == csz[best])
                        half = sz == 8 ? -1 : 0;
                    else if (csz[best] == 8 && sz == 4 && (off == coff[best] || off == coff[best] + 4))
                        half = off == coff[best] ? 0 : 1;
                    else
                        continue;
                    if (sz == 8 && o->i[i].op[0].half)
                        continue;
                    repl[i] = nho;
                    rhalf[i] = half;
                    ho[nho].n++;
                }
            }
            /* (a load of a half is no candidate of its own any more) */
            for (k = 0; k < ncand; k++)
                if (ccnt[k] > 0 && csz[best] == 8 && csz[k] == 4 && (coff[k] == coff[best] || coff[k] == coff[best] + 4))
                    ccnt[k] = 0;
            if (getenv("PX_HOISTLOG"))
                fprintf(stderr, "hoist: [R1+0x%lx] of %ld bytes into R%d in front of instruction %d (line %ld), for %d loads\n", ho[nho].off, ho[nho].sz, r, first[hb],
                        o->i[first[hb]].stmt >= 0 && o->i[first[hb]].stmt < o->f->nst ? (long)o->f->st[o->i[first[hb]].stmt].line : -1L, ho[nho].n);
            nho++;
            ntot++;
        }
        /* (the registers taken are named in the loop now: for the loops within) */
        for (k = ho0; k < nho; k++) {
            int q;
            for (b = 0; b < nb; b++)
                if (body[b])
                    for (q = ho[k].r; q < ho[k].r + ho[k].sz / 4; q++)
                        HO_SET(ref + (size_t)b * RW, q);
        }
        if (nho > ho0 && newlab[first[hb]] < 0) {
            newlab[first[hb]] = o->nlab++;
            ool[first[hb]] = (unsigned char)far;
        }
        /* (the branches to its first instruction from outside go to the loads: marked by their block) */
        if (nho > ho0)
            for (i = 0; i < ni; i++)
                if (!body[blk[i]] && o->i[i].target >= 0 && !strcmp(o->i[i].text, "BRA") && o->i[i].target == hl)
                    rhalf[i] = -2 - newlab[first[hb]];
        if (nho > ho0) {
            int at = first[hb], cls = far ? 2 : 1, st = o->i[at].stmt, te[64];
            long es[64];
            /* (the stores of what is put aside first: the loads then go over those registers) */
            for (k = 0; k < nev; k++) {
                te[k] = newvreg(o, PX_R_B32, capv);
                o->phys = (int *)realloc(o->phys, ((size_t)o->nv + 1) * sizeof(int));
                o->phys[te[k]] = evr[k];
                *top = (*top + 3) / 4 * 4;
                es[k] = *top;
                *top += 4;
                HO_SET(resv, evr[k]);
                ho_item(&it, &nit, &capit, at, cls, "STL", es[k], te[k], 0, st);
                if (getenv("PX_HOISTLOG"))
                    fprintf(stderr, "hoist: R%d is kept at [R1+0x%lx] over the loop at instruction %d\n", evr[k], es[k], at);
            }
            nevtot += nev;
            for (k = ho0; k < nho; k++)
                ho_item(&it, &nit, &capit, at, cls, ho[k].sz == 8 ? "LDL.64" : "LDL", ho[k].off, ho[k].t, 1, st);
            for (b = 0; b < nb && nev; b++)
                if (body[b]) {
                    const struct px_minsn *mi = &o->i[last[b]];
                    int bssy = !strncmp(mi->text, "BSSY", 4);
                    int uncond = !bssy && ends_block(mi) && mi->guard < 0 && !mi->fall;
                    int t = !bssy && mi->target >= 0 && mi->target < o->nlab ? lab2blk[mi->target] : -1;
                    if (!uncond && b + 1 < nb && !body[b + 1])
                        for (k = 0; k < nev; k++)
                            ho_item(&it, &nit, &capit, first[b + 1], 0, "LDL", es[k], te[k], 1, mi->stmt);
                    if (t >= 0 && !body[t]) {
                        if (stublab[last[b]] < 0) {
                            stublab[last[b]] = o->nlab++;
                            nstub++;
                        }
                        for (k = 0; k < nev; k++)
                            ho_item(&it, &nit, &capit, last[b], 3, "LDL", es[k], te[k], 1, mi->stmt);
                    }
                }
        }
    }
    if (nho) {
        int x, f1;
        w = (struct px_minsn *)malloc(((size_t)ni * 2 + (size_t)nit + 2 * (size_t)nho + 2 * (size_t)nstub + 8) * sizeof *w);
        k = 0;
        for (i = 0; i < ni; i++) {
            struct px_minsn cur = o->i[i];
            for (x = 0; x < nit; x++)
                if (it[x].at == i && it[x].cls == 0)
                    w[k++] = it[x].m;
            for (x = 0, f1 = 1; x < nit; x++)
                if (it[x].at == i && it[x].cls == 1) {
                    w[k] = it[x].m;
                    w[k++].label = f1 ? newlab[i] : -1;
                    f1 = 0;
                }
            if (cur.target >= 0 && stublab[i] >= 0)
                cur.target = stublab[i];
            else if (repl[i] < 0 && rhalf[i] <= -2 && cur.target >= 0)
                cur.target = -2 - rhalf[i];
            if (repl[i] >= 0) {
                int nm = rhalf[i] < 0 ? 2 : 1;
                for (x = 0; x < nm; x++) {
                    struct px_minsn *m = &w[k++];
                    *m = cur;
                    strcpy(m->text, "MOV \1" "0, \1" "1");
                    m->nop = 2;
                    m->op[1] = cur.op[0];
                    m->op[1].def = 0;
                    m->op[1].v = ho[repl[i]].t;
                    m->op[1].half = (unsigned char)(rhalf[i] < 0 ? x : rhalf[i]);
                    if (rhalf[i] < 0)
                        m->op[0].half = (unsigned char)x;
                    if (x)
                        m->label = -1;
                }
                continue;
            }
            w[k++] = cur;
        }
        /* behind the function: the loads that stand apart, each lot with its branch on */
        for (i = 0; i < ni; i++) {
            int tg = -1;
            for (j = 2; j <= 3; j++) {
                if (j == 2 ? !(newlab[i] >= 0 && ool[i]) : stublab[i] < 0)
                    continue;
                for (x = 0, f1 = 1; x < nit; x++)
                    if (it[x].at == i && it[x].cls == j) {
                        w[k] = it[x].m;
                        w[k++].label = f1 ? (j == 2 ? newlab[i] : stublab[i]) : -1;
                        f1 = 0;
                    }
                tg = j == 2 ? o->i[i].label : rhalf[i] <= -2 ? -2 - rhalf[i] : o->i[i].target;
                memset(&w[k], 0, sizeof *w);
                strcpy(w[k].text, "BRA");
                w[k].guard = -1;
                w[k].label = f1 ? (j == 2 ? newlab[i] : stublab[i]) : -1;
                w[k].target = tg;
                w[k].stmt = o->i[i].stmt;
                k++;
            }
        }
        free(o->i);
        o->i = w;
        o->ni = k;
        if (getenv("PX_HOISTLOG"))
            fprintf(stderr, "hoist: %d values are loaded in front of a loop, %d registers kept in the frame over one\n", nho, nevtot);
    }
    free(it);
    free(stublab);
#undef HO_BIT
#undef HO_SET
    free(blk);
    free(first);
    free(lab2blk);
    free(in);
    free(p0);
    free(loops);
    free(body);
    free(repl);
    free(ho);
    free(dom);
    free(lbody);
    free(lord);
    free(ool);
#undef HO_DOM
}

/* A value in a uniform register is read where it is used: "MOV t, UR5; ISETP P0, PT, a, t, PT" is "ISETP P0,
   PT, a, UR5, PT" - the second source of ISETP, IADD, IMAD, SEL, LOP3, VIMNMX and LEA may be a uniform
   register, as ptxas has them. Where the copy is the first source the two change places if that is the same
   (IADD, IMAD, VIMNMX; ISETP with its comparison turned round; SEL with its predicate the other way). The
   copy goes when all its readers have it so; each is asked of px_asm first. (PX_NOURFOLD; PX_URFOLDLOG.) */
static int uf_try(const struct px_mfunc *o, struct px_minsn *u, int t, int ur)
{
    static const char *const sw[][2] = {{".LT.", ".GT."}, {".GT.", ".LT."}, {".LE.", ".GE."}, {".GE.", ".LE."}, {".EQ.", ".EQ."}, {".NE.", ".NE."}};
    struct px_minsn n = *u;
    struct sass_insn si;
    const char *er = 0;
    char mn[48], arg[12][40], line[PX_MTEXT + 64], want[4];
    int na = 0, k, p = -1, cnt = 0, a = -1, bi, ai, comm = 0, isel = 0, iset = 0, addr = 0, zero = 0;
    const char *q = u->text, *e;
    for (k = 0; k < u->nop; k++)
        if (u->op[k].v == t) {
            cnt++;
            p = k;
        }
    /* (a pair of uniform registers, "MOV.64 t, UR6": the upper half of t is the second of them; an
       instruction that reads t's 64 bits - IADD.64 - names the first. PX_NOURFOLD64: the copy stays) */
    if (cnt != 1 || u->op[p].def || p > 9)
        return 0;
    if (u->op[p].half) {
        if (u->op[p].half != 1 || width(o->vkind[t]) != 2)
            return 0;
        ur++;
    }
    e = strchr(q, ' ');
    if (!e || e - q >= (int)sizeof mn)
        return 0;
    memcpy(mn, q, (size_t)(e - q));
    mn[e - q] = 0;
    for (q = e + 1; *q;) {
        e = strstr(q, ", ");
        if (!e)
            e = q + strlen(q);
        if (na >= 12 || e - q >= 40)
            return 0;
        memcpy(arg[na], q, (size_t)(e - q));
        arg[na++][e - q] = 0;
        q = *e ? e + 2 : e;
    }
    want[0] = 1, want[1] = (char)('0' + p), want[2] = 0;
    for (k = 0; k < na; k++)
        if (!strcmp(arg[k], want))
            a = k;
    if (a < 0) {
        /* (negated, or within something - but the base of an address in shared memory is a uniform register
           as it stands, "LDS.64 R96, [UR15+0x6910]" is ptxas's: ufsm's forward kernels read what the block
           keeps there at a base that is the block's, 136 copies in one of them. only with PX_URFOLDX: not timed yet) */
        if (strncmp(mn, "LDS", 3) || !getenv("PX_URFOLDX"))
            return 0;
        for (k = 0; k < na && a < 0; k++)
            if (arg[k][0] == '[' && arg[k][1] == want[0] && arg[k][2] == want[1]) {
                char tmp[40];
                if (strlen(arg[k]) + 4 >= sizeof tmp)
                    return 0;
                sprintf(tmp, "[UR%d%s", ur, arg[k] + 3);
                strcpy(arg[k], tmp);
                a = k;
                addr = 1;
            }
        if (a < 0)
            return 0;
    }
    if (addr)
        bi = a, ai = -1;
    /* (what shifts, and the 64-bit SEL: where it stands, if the machine has the instruction so - a parameter's
       sign for a 64-bit product is "SHF.R.S32.HI R5, RZ, 0x1f, R16" of a copy. only with PX_URFOLDX: not timed yet) */
    else if ((!strncmp(mn, "SHF.", 4) || !strcmp(mn, "SEL.64")) && getenv("PX_URFOLDX"))
        bi = a, ai = -1;
    else if (!strncmp(mn, "ISETP.", 6))
        bi = 3, ai = 2, iset = 1;
    else if (!strcmp(mn, "IADD") || (!strcmp(mn, "IADD.64") && width(o->vkind[t]) == 2) || !strcmp(mn, "IMAD") || !strcmp(mn, "IMAD.WIDE") || !strcmp(mn, "IMAD.WIDE.U32") || !strcmp(mn, "IMAD.HI") || !strcmp(mn, "IMAD.HI.U32") ||
             !strcmp(mn, "VIMNMX.S32") || !strcmp(mn, "VIMNMX.U32"))
        bi = 2, ai = 1, comm = 1;
    else if (!strcmp(mn, "SEL"))
        bi = 2, ai = 1, isel = 1;
    else if (!strcmp(mn, "LOP3.LUT") || !strcmp(mn, "LEA"))
        bi = 2, ai = 1;
    /* (the floating point ones: a product's or a sum's second source, a fused product's second or third -
       "FFMA.FTZ y, x, UR14, R98" is how ptxas scales a channel. PX_NOURFOLDF) */
    else if (getenv("PX_NOURFOLDF"))
        return 0;
    else if (!strcmp(mn, "FMUL") || !strcmp(mn, "FMUL.FTZ") || !strcmp(mn, "FADD") || !strcmp(mn, "FADD.FTZ"))
        bi = 2, ai = 1, comm = 1;
    else if (!strcmp(mn, "FFMA") || !strcmp(mn, "FFMA.FTZ"))
        bi = a == 3 ? 3 : 2, ai = 1, comm = 1;
    else
        return 0;
    if (na <= bi)
        return 0;
    /* (compared with nothing, "ISETP.NE.AND P0, PT, t, 0x0, PT": RZ is the first then - 131 of the 637 copies
       from uniform registers that one forward kernel had left. only with PX_URFOLDX: not timed yet) */
    if (a == ai && iset && (!strcmp(arg[bi], "0x0") || !strcmp(arg[bi], "RZ")) && getenv("PX_URFOLDX"))
        strcpy(arg[bi], "RZ"), zero = 1;
    if (a == ai && ((arg[bi][0] == 1 && !arg[bi][2]) || zero)) {
        char tmp[40];
        if (iset) {
            char *c = 0;
            for (k = 0; k < 6 && !c; k++)
                if ((c = strstr(mn, sw[k][0])) != 0)
                    memcpy(c, sw[k][1], 4);
            if (!c)
                return 0;
        } else if (isel) {
            if (na != 4)
                return 0;
            if (arg[3][0] == '!')
                memmove(arg[3], arg[3] + 1, strlen(arg[3]));
            else if (strlen(arg[3]) < 38) {
                memmove(arg[3] + 1, arg[3], strlen(arg[3]) + 1);
                arg[3][0] = '!';
            } else
                return 0;
        } else if (!comm)
            return 0;
        strcpy(tmp, arg[ai]);
        strcpy(arg[ai], arg[bi]);
        strcpy(arg[bi], tmp);
        a = bi;
    }
    if (a != bi)
        return 0;
    if (!addr)
        sprintf(arg[bi], "UR%d", ur);
    /* (the operand goes: those behind it are one lower) */
    for (k = p; k + 1 < n.nop; k++)
        n.op[k] = n.op[k + 1];
    n.nop--;
    k = (int)strlen(mn);
    memcpy(n.text, mn, (size_t)k);
    n.text[k++] = ' ';
    for (a = 0; a < na; a++) {
        char *c;
        int l = (int)strlen(arg[a]);
        for (c = arg[a]; *c; c++)
            if (*c == 1 && c[1] > '0' + p)
                c[1]--;
        if (k + l + 3 >= PX_MTEXT)
            return 0;
        if (a) {
            n.text[k++] = ',';
            n.text[k++] = ' ';
        }
        memcpy(n.text + k, arg[a], (size_t)l);
        k += l;
    }
    n.text[k] = 0;
    px_mprint_phys(o, &n, line);
    {
        char *c = line;
        if (*c == '@' && (c = strchr(c, ' ')) != 0)
            c++;
        if (!c || !px_asm(c, 0, &si, &er))
            return 0;
    }
    *u = n;
    return 1;
}

static void ra_urfold(struct px_mfunc *o)
{
    int ni = o->ni, i, j, k, nf = 0, nm = 0, nr = 0, *uses;
    if (getenv("PX_NOURFOLD"))
        return;
    uses = (int *)calloc((size_t)o->nv + 1, sizeof(int));
    for (i = 0; i < ni; i++) {
        if (o->i[i].guard >= 0)
            uses[o->i[i].guard]++;
        for (k = 0; k < o->i[i].nop; k++)
            if (!o->i[i].op[k].def)
                uses[o->i[i].op[k].v]++;
            else
                uses[o->i[i].op[k].v] += 1 << 16; /* (written how often: above) */
    }
    /* (a uniform register written once in the whole kernel - an R2UR behind the value's only write - has that value
       wherever it is read after: its copy goes into every reader, past labels and however many there are. A loop's
       uniform values (ur_pro) have their copy in front of the loop, where ra_hoist put it. PX_NOURFOLDG) */
    if (!getenv("PX_NOURFOLDG")) {
        int urw[64];
        memset(urw, 0, sizeof urw);
        for (i = 0; i < ni; i++) {
            const char *q = strchr(o->i[i].text, ' ');
            int m;
            if (!q || strncmp(q + 1, "UR", 2) || q[3] < '0' || q[3] > '9')
                continue;
            m = atoi(q + 3);
            if (m < 0 || m > 62)
                continue;
            urw[m]++;
            if (strstr(o->i[i].text, ".64 ") && strstr(o->i[i].text, ".64 ") < q + 1 && m < 62)
                urw[m + 1]++;
            if (strncmp(o->i[i].text, "R2UR ", 5) && strncmp(o->i[i].text, "LDCU", 4))
                urw[m] += 2; /* (written by something else: a call's restore, instruction selection's) */
        }
        for (i = 0; i < ni; i++) {
            struct px_minsn *mi = &o->i[i];
            int t, ur, n = 0, ok = 1;
            if (strncmp(mi->text, "MOV \1" "0, UR", 10) || mi->nop != 1 || mi->guard >= 0 || !mi->op[0].def || mi->op[0].half ||
                width(o->vkind[mi->op[0].v]) != 1 || mi->text[10] < '0' || mi->text[10] > '9')
                continue;
            t = mi->op[0].v;
            ur = atoi(mi->text + 10);
            if (ur < UR_FIRST || ur > UR_LAST || urw[ur] != 1 || uses[t] >> 16 != 1 || !(uses[t] & 0xffff))
                continue;
            for (j = 0; j < ni && ok; j++) {
                struct px_minsn c;
                int has = 0;
                if (j == i) continue;
                if (o->i[j].guard == t)
                    ok = 0;
                for (k = 0; k < o->i[j].nop; k++)
                    has += o->i[j].op[k].v == t;
                if (!has)
                    continue;
                if (j < i) ok = 0; /* (read above its copy: through a loop's back edge, another value) */
                c = o->i[j];
                if (!uf_try(o, &c, t, ur))
                    ok = 0;
                n++;
            }
            if (!ok || n != (uses[t] & 0xffff))
                continue;
            for (j = i + 1; j < ni; j++)
                for (k = 0; k < o->i[j].nop; k++)
                    if (o->i[j].op[k].v == t) {
                        if (uf_try(o, &o->i[j], t, ur))
                            nr++;
                        break;
                    }
            mi->text[0] = 0;
            mi->nop = 0;
            nf++;
            nm++;
        }
    }
    for (i = 0; i < ni; i++) {
        struct px_minsn *mi = &o->i[i];
        int t, ur, n = 0, ok = 1, part = getenv("PX_URFOLDX") != 0;
        int w64 = !strncmp(mi->text, "MOV.64 \1" "0, UR", 13) && !getenv("PX_NOURFOLD64"), tx = w64 ? 13 : 10;
        if ((!w64 && strncmp(mi->text, "MOV \1" "0, UR", 10)) || mi->nop != 1 || mi->guard >= 0 || !mi->op[0].def || mi->op[0].half ||
            width(o->vkind[mi->op[0].v]) != (w64 ? 2 : 1) || mi->text[tx] < '0' || mi->text[tx] > '9')
            continue;
        nm++;
        t = mi->op[0].v;
        ur = atoi(mi->text + tx);
        /* (each reader for itself: the copy stays for those that need it, and the others do not wait for it -
           one copy serves all the readers of its straight line. only with PX_URFOLDX, not timed yet; without: all of them or none, 8 at most) */
        if (uses[t] >> 16 != 1 || !(uses[t] & 0xffff) || (!part && (uses[t] & 0xffff) > 8))
            continue;
        if (!part) {
            /* (first whether all of them can) */
            for (j = i + 1; j < ni && ok && n < (uses[t] & 0xffff); j++) {
                struct px_minsn c;
                int has = 0;
                if (o->i[j].label >= 0 || ends_block(&o->i[j - 1]))
                    break;
                if (o->i[j].guard == t)
                    ok = 0;
                for (k = 0; k < o->i[j].nop; k++)
                    has += o->i[j].op[k].v == t;
                if (ur_wr(o->i[j].text) >= 0 && (ur_wr(o->i[j].text) == ur || (w64 && ur_wr(o->i[j].text) == ur + 1)))
                    ok = 0;
                if (!has)
                    continue;
                c = o->i[j];
                if (!uf_try(o, &c, t, ur))
                    ok = 0;
                n++;
            }
            if (!ok || n != (uses[t] & 0xffff))
                continue;
            n = 0;
        }
        for (j = i + 1; j < ni && n < (uses[t] & 0xffff); j++) {
            int has = 0;
            if (o->i[j].label >= 0 || ends_block(&o->i[j - 1]))
                break;
            /* (the uniform register written again before the reader: not the value the copy took) */
            if (ur_wr(o->i[j].text) >= 0 && (ur_wr(o->i[j].text) == ur || (w64 && ur_wr(o->i[j].text) == ur + 1)))
                break;
            if (o->i[j].guard == t)
                ok = 0;
            for (k = 0; k < o->i[j].nop; k++)
                has += o->i[j].op[k].v == t;
            if (!has)
                continue;
            if (uf_try(o, &o->i[j], t, ur))
                nr++;
            else
                ok = 0;
            n++;
        }
        if (!ok || n != (uses[t] & 0xffff))
            continue;
        mi->text[0] = 0;
        mi->nop = 0;
        nf++;
    }
    /* (the copies that went: out, but for those that carry a label) */
    for (i = j = 0; i < ni; i++)
        if (o->i[i].text[0] || o->i[i].label >= 0 || o->i[i].nop)
            { if (j != i) o->i[j] = o->i[i]; j++; }
    o->ni = j;
    if (getenv("PX_URFOLDLOG"))
        fprintf(stderr, "urfold: %d of %d copies from uniform registers are read where they are used (%d readers)\n", nf, nm, nr);
    free(uses);
}

/* A load from the frame goes up its straight line as far as its register is not named and the slot not
   stored: what reads it then waits the less of the 150 cycles it takes. At most PX_LDLUP instructions (24;
   0: not). */
/* What is computed once and read far away need not be kept at all: a register that goes to the frame, with one
   write of the whole of it by an instruction that only computes (rm_ok), whose sources are written once too
   and are at hand wherever it is read - in a register of their own up to its last reader at least, in a
   uniform register or the constant bank, or made again themselves - is made again in front of every reader,
   in a register for that reader alone, and its own instruction goes. A load from the frame is waited for some
   150 cycles; the instruction made again is one cycle, and the store goes too. (ptxas's code for the fp4
   wgrad kernel has not one load from the frame, with the same 94 registers.) One write that is not under a
   guard is before all its readers, so the sources are still what they were. PX_REMATMAX: so many
   instructions at most for one reader (2); PX_NOREMAT; PX_REMATLOG. */
static int rm_ok(const struct px_minsn *mi)
{
    static const char *const ok[] = {"MOV", "SEL", "LOP3", "IADD", "SHF", "IMAD", "LEA", "VIMNMX", "IABS", 0};
    char m[40];
    int k, n = 0;
    const char *p = mi->text;
    if (!*p || mi->guard >= 0 || mi->target >= 0 || mi->nop < 1 || mi->nop > 4 || strchr(p, '%') || strchr(p, '['))
        return 0;
    while (*p && *p != ' ' && *p != '.' && n < 39)
        m[n++] = *p++;
    m[n] = 0;
    if (!strcmp(m, "S2R"))
        return getenv("PX_REMATS2R") ? atoi(getenv("PX_REMATS2R")) == 2 ? strstr(mi->text, "SR_TID") != 0 : atoi(getenv("PX_REMATS2R")) == 1 :
               strstr(mi->text, "SR_TID") || (!px_ra_s2r && strstr(mi->text, "SR_CTAID"));
    for (k = 0; ok[k]; k++)
        if (!strcmp(m, ok[k]))
            return 1;
    return 0;
}

struct rm {
    struct px_mfunc *o;
    const struct px_minsn *in; /* the instructions as they were */
    struct px_minsn *out;
    const long *slot;
    const unsigned char *nd;
    unsigned char *helped; /* made again for another's sake: its own instruction goes if nothing reads it any more */
    int n, nv, *capv, *di, *lu, *cost, stmt;
    int cv[8], ct[8], cb[8], nc;
};

/* (a source is at hand: in a uniform register or the bank, or in a register of its own as far as lim) */
static int rm_athand(const struct rm *r, int y, int lim)
{
    return r->slot[y] >= LDC_BASE || (r->slot[y] < 0 && r->lu[y] >= lim);
}

/* how many instructions make v again where what is read up to instruction lim is at hand; 99: more than budget,
   or not at all */
static int rm_cost(const struct rm *r, int v, int lim, int budget)
{
    const struct px_minsn *d = &r->in[r->di[v]];
    int c = 1, k;
    if (budget < 1 || r->nd[v] != 1 || r->o->vkind[v] == PX_R_PRED || !rm_ok(d) || d->op[0].v != v)
        return 99;
    for (k = 1; k < d->nop; k++) {
        int y = d->op[k].v;
        if (d->op[k].def || y == v || r->nd[y] != 1)
            return 99;
        if (rm_athand(r, y, lim))
            continue;
        c += rm_cost(r, y, lim, budget - c);
        if (c > budget)
            return 99;
    }
    return c;
}

static int rm_get(struct rm *r, int v, int lim)
{
    struct px_minsn m;
    int k, t;
    for (k = 0; k < r->nc; k++)
        if (r->cv[k] == v && r->n - r->cb[k] <= 12)
            return r->ct[k];
    m = r->in[r->di[v]];
    m.label = -1;
    m.stmt = r->stmt;
    for (k = 1; k < m.nop; k++)
        if (!rm_athand(r, m.op[k].v, lim)) {
            r->helped[m.op[k].v] = 1;
            m.op[k].v = rm_get(r, m.op[k].v, lim);
        }
    t = newvreg(r->o, r->o->vkind[v], r->capv);
    m.op[0].v = t;
    r->out[r->n++] = m;
    for (k = 0; k < r->nc; k++)
        if (r->cv[k] == v)
            break;
    if (k == r->nc && r->nc == 8) {
        memmove(r->cv, r->cv + 1, 7 * sizeof(int));
        memmove(r->ct, r->ct + 1, 7 * sizeof(int));
        memmove(r->cb, r->cb + 1, 7 * sizeof(int));
        k = --r->nc;
    }
    r->cv[k] = v, r->ct[k] = t, r->cb[k] = r->n;
    if (k == r->nc)
        r->nc++;
    return t;
}

static int ra_remat(struct px_mfunc *o, int *vict, int nvict, long *slot, int nv0, int *capv)
{
    int ni = o->ni, nv = o->nv, i, k, q, x, nrm = 0, extra = 0, maxc = getenv("PX_REMATMAX") ? atoi(getenv("PX_REMATMAX")) : 2;
    unsigned char *nd, *helped;
    int *di, *lu, *cost, *nu;
    struct rm r;
    if (getenv("PX_NOREMAT") || maxc <= 0 || !nvict || nv != nv0)
        return nvict;
    nd = (unsigned char *)calloc((size_t)nv + 1, 1);
    helped = (unsigned char *)calloc((size_t)nv + 1, 1);
    di = (int *)calloc((size_t)nv + 1, sizeof(int));
    lu = (int *)calloc((size_t)nv + 1, sizeof(int));
    cost = (int *)calloc((size_t)nv + 1, sizeof(int));
    nu = (int *)calloc((size_t)nv + 1, sizeof(int));
    for (i = 0; i < ni; i++) {
        const struct px_minsn *mi = &o->i[i];
        if (mi->guard >= 0)
            lu[mi->guard] = i;
        for (k = 0; k < mi->nop; k++) {
            int v = mi->op[k].v;
            lu[v] = i;
            if (mi->op[k].def) {
                if (nd[v] < 2)
                    nd[v]++;
                di[v] = i;
                if (mi->op[k].half || mi->op[k].def != 1 || k != 0 || mi->guard >= 0 ||
                    (wide(o->vkind[v]) && !strstr(mi->text, "64") && !strstr(mi->text, "WIDE")) || o->vkind[v] == PX_R_B128)
                    nd[v] = 2;
            }
        }
    }
    for (i = 0; i < o->npack; i++) {
        nd[o->pack[i].g] = 2;
        for (k = 0; k < o->pack[i].n; k++)
            nd[o->pack[i].v[k]] = 2;
    }
    memset(&r, 0, sizeof r);
    r.o = o, r.in = o->i, r.nv = nv, r.capv = capv, r.di = di, r.cost = cost, r.lu = lu, r.slot = slot, r.nd = nd, r.helped = helped;
    for (x = 0; x < nvict; x++) {
        int v = vict[x], c;
        if (slot[v] < 0 || slot[v] >= LDC_BASE)
            continue;
        c = rm_cost(&r, v, lu[v], maxc);
        if (c <= maxc) {
            cost[v] = c;
            nrm++;
        }
    }
    if (getenv("PX_REMATLOG") && atoi(getenv("PX_REMATLOG")) > 1)
        for (x = 0; x < nvict; x++) {
            int v = vict[x];
            const struct px_minsn *d = &o->i[di[v]];
            if (slot[v] < 0 || slot[v] >= LDC_BASE)
                continue;
            fprintf(stderr, "remat v%d: %d writes %d last %d: %.30s |", v, cost[v], nd[v], lu[v], d->text);
            for (k = 1; k < d->nop; k++) {
                int y = d->op[k].v;
                fprintf(stderr, " v%d(writes %d, %s, last %d)", y, nd[y], slot[y] >= LDC_BASE ? "uniform" : slot[y] >= 0 ? "frame" : "register", lu[y]);
            }
            fprintf(stderr, "\n");
            for (k = 1; k < d->nop; k++) {
                int y = d->op[k].v, q2;
                const struct px_minsn *e = &o->i[di[y]];
                if (rm_athand(&r, y, lu[v]))
                    continue;
                fprintf(stderr, "    v%d: %.30s |", y, nd[y] ? e->text : "(never written)");
                for (q2 = 1; nd[y] && q2 < e->nop; q2++)
                    fprintf(stderr, " v%d(writes %d, %s, last %d)", e->op[q2].v, nd[e->op[q2].v], slot[e->op[q2].v] >= LDC_BASE ? "uniform" : slot[e->op[q2].v] >= 0 ? "frame" : "register", lu[e->op[q2].v]);
                fprintf(stderr, "\n");
            }
        }
    if (!nrm) {
        free(nd), free(di), free(lu), free(cost), free(nu), free(helped);
        return nvict;
    }
    for (i = 0; i < ni; i++)
        for (k = 0; k < o->i[i].nop; k++)
            if (!o->i[i].op[k].def)
                extra += cost[o->i[i].op[k].v];
    r.out = (struct px_minsn *)malloc(((size_t)ni + (size_t)extra + 16) * sizeof *r.out);
    for (i = 0; i < ni; i++) {
        struct px_minsn cur = o->i[i];
        int first;
        if (cur.label >= 0)
            r.nc = 0;
        if (cur.nop && cur.op[0].def && cost[cur.op[0].v] && di[cur.op[0].v] == i) {
            if (cur.label >= 0) { /* (the label's place stays) */
                struct px_minsn *m = &r.out[r.n++];
                memset(m, 0, sizeof *m);
                m->guard = m->target = -1;
                m->label = cur.label;
                m->stmt = cur.stmt;
            }
            continue;
        }
        first = r.n;
        r.stmt = cur.stmt;
        for (k = 0; k < cur.nop; k++) {
            int v = cur.op[k].v, t;
            if (cur.op[k].def || v >= nv || !cost[v])
                continue;
            t = rm_get(&r, v, lu[v]);
            for (q = 0; q < cur.nop; q++)
                if (cur.op[q].v == v && !cur.op[q].def)
                    cur.op[q].v = t;
        }
        if (r.n > first && cur.label >= 0) {
            r.out[first].label = cur.label;
            cur.label = -1;
        }
        r.out[r.n++] = cur;
        if (cur.target >= 0)
            r.nc = 0;
    }
    /* (what was made again for another's sake and is read by nothing now: its instruction goes, and so on back) */
    for (i = 0; i < r.n; i++) {
        if (r.out[i].guard >= 0 && r.out[i].guard < nv)
            nu[r.out[i].guard]++;
        for (k = 0; k < r.out[i].nop; k++)
            if (!r.out[i].op[k].def && r.out[i].op[k].v < nv)
                nu[r.out[i].op[k].v]++;
    }
    for (i = r.n - 1; i >= 0; i--) {
        struct px_minsn *m = &r.out[i];
        int v = m->nop ? m->op[0].v : -1;
        if (v < 0 || v >= nv || !m->op[0].def || !helped[v] || nu[v] || nd[v] != 1 || slot[v] >= 0 || !rm_ok(m))
            continue;
        for (k = 1; k < m->nop; k++)
            if (m->op[k].v < nv)
                nu[m->op[k].v]--;
        m->text[0] = 0;
        m->nop = 0;
        extra++;
    }
    for (i = 0, k = 0; i < r.n; i++)
        if (r.out[i].text[0] || r.out[i].label >= 0)
            r.out[k++] = r.out[i];
    if (getenv("PX_REMATLOG"))
        fprintf(stderr, "remat: %d of %d registers for the frame are made again where they are read: %d instructions were %d\n", nrm, nvict, k, ni);
    free(o->i);
    o->i = r.out;
    o->ni = k;
    for (x = 0, k = 0; x < nvict; x++) {
        if (cost[vict[x]])
            slot[vict[x]] = -1;
        else
            vict[k++] = vict[x];
    }
    free(nd), free(di), free(lu), free(cost), free(nu), free(helped);
    return k;
}

static char *xc_at;
static int xc_emit(struct px_minsn *ni, int *n, int stmt)
{
    memset(&ni[*n], 0, sizeof ni[*n]);
    ni[*n].guard = -1, ni[*n].label = -1, ni[*n].target = -1, ni[*n].stmt = stmt;
    xc_at = ni[*n].text;
    return (*n)++;
}

static void xc_text(const char *fmt, long a, long b)
{
    sprintf(xc_at, fmt, a, b);
}

/* The call of a function that is the driver's (vprintf; px_isel's "XCALL result, format, arguments, place"), now
   that the registers are known. As ptxas calls it: the two arguments in R4:R5 and R6:R7, the address from bank
   4 in R8, the address to come back to in R20:R21 (LEPC), CALL.ABS.NOINC R8, the result in R4 - those two
   instructions as the words ptxas has for them, the tables have no class for either. What the function leaves
   as it was is not known here, so nothing is taken for kept: R0 and R2 to R15, R20 and R21, the predicates and
   all uniform registers go into the frame in front and come back behind (some 370 instructions for one call,
   of something that prints). */
static void ra_xcall(struct px_mfunc *o, long *top)
{
    static const int sv[] = {0, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 20, 21};
    enum { NSV = 17, NUR = 64, PER = 4 + NSV + 2 + 2 * NUR + 4 + 2 + 3 + 1 + 2 * NUR + 2 + NSV + 1 + 4 };
    int i, k, nx = 0, n = 0;
    long base, a0, rt, pd, rg, ur;
    struct px_minsn *ni;
    for (i = 0; i < o->ni; i++)
        nx += !strncmp(o->i[i].text, "XCALL ", 6);
    if (!nx)
        return;
    base = (*top + 7) / 8 * 8;
    if (base < 8)
        base = 8;
    a0 = base, rt = a0 + 16, pd = rt + 4, rg = pd + 4, ur = rg + 4 * NSV;
    *top = ur + 4 * NUR;
    ni = (struct px_minsn *)malloc(((size_t)o->ni + (size_t)nx * PER + 1) * sizeof *ni);
#define XI xc_emit(ni, &n, o->i[i].stmt), xc_text
    for (i = 0; i < o->ni; i++) {
        const struct px_minsn *mi = &o->i[i];
        int pr, pf, pa, first = n;
        long slot;
        if (strncmp(mi->text, "XCALL ", 6) || mi->nop != 3) {
            ni[n++] = *mi;
            continue;
        }
        pr = o->phys[mi->op[0].v] + mi->op[0].half, pf = o->phys[mi->op[1].v], pa = o->phys[mi->op[2].v];
        slot = strtol(strrchr(mi->text, ' ') + 1, 0, 16);
        XI("STL [R1+0x%lx], R%ld", a0, (long)pf);
        XI("STL [R1+0x%lx], R%ld", a0 + 4, (long)pf + 1);
        XI("STL [R1+0x%lx], R%ld", a0 + 8, (long)pa);
        XI("STL [R1+0x%lx], R%ld", a0 + 12, (long)pa + 1);
        for (k = 0; k < NSV; k++)
            XI("STL [R1+0x%lx], R%ld", rg + 4 * k, (long)sv[k]);
        XI("P2R R0, PR, RZ, 0x7f", 0L, 0L);
        XI("STL [R1+0x%lx], R0", pd, 0L);
        for (k = 0; k < NUR; k++) {
            XI("MOV R0, UR%ld", (long)k, 0L);
            XI("STL [R1+0x%lx], R0", ur + 4 * k, 0L);
        }
        for (k = 0; k < 4; k++)
            XI("LDL R%ld, [R1+0x%lx]", 4L + k, a0 + 4 * k);
        if (slot)
            XI("LDC.64 R8, c[0x4][0x%lx]", slot, 0L);
        else {
            XI("MOV R8, 0x0", 0L, 0L);
            XI("LDC.64 R8, c[0x4][R8]", 0L, 0L);
        }
        XI(".word128 0x000fce0000000000000000001014794e", 0L, 0L);
        XI(".word128 0x023fea0003c000000000000008007343", 0L, 0L);
        XI("STL [R1+0x%lx], R4", rt, 0L);
        for (k = 0; k < NUR; k++) {
            XI("LDL R0, [R1+0x%lx]", ur + 4 * k, 0L);
            XI("R2UR UR%ld, R0", (long)k, 0L);
        }
        XI("LDL R0, [R1+0x%lx]", pd, 0L);
        XI("R2P PR, R0, 0x7f", 0L, 0L);
        for (k = 0; k < NSV; k++)
            XI("LDL R%ld, [R1+0x%lx]", (long)sv[k], rg + 4 * k);
        XI("LDL R%ld, [R1+0x%lx]", (long)pr, rt);
        ni[first].label = mi->label;
    }
#undef XI
    free(o->i);
    o->i = ni;
    o->ni = n;
    if (o->nregs < 22)
        o->nregs = 22;
}

static void ra_ldlup(struct px_mfunc *o)
{
    int ni = o->ni, i, j, k, nmv = 0, far = 0, maxup = getenv("PX_LDLUP") ? atoi(getenv("PX_LDLUP")) : 24;
    if (maxup <= 0)
        return;
    for (i = 1; i < ni; i++) {
        struct px_minsn ld;
        long off, sz, o2, s2;
        int r0, r1, to = i;
        if (!ho_ldl(&o->i[i], "LDL", &off, &sz) || o->i[i].nop != 1 || o->i[i].guard >= 0 || o->i[i].label >= 0 || o->phys[o->i[i].op[0].v] < 0)
            continue;
        r0 = o->phys[o->i[i].op[0].v] + o->i[i].op[0].half;
        r1 = r0 + (int)(sz / 4) - 1;
        for (j = i - 1; j >= 0 && i - j <= maxup; j--) {
            const struct px_minsn *mi = &o->i[j];
            int hit = 0;
            const char *q;
            if (ends_block(mi) || !mi->text[0])
                break;
            for (k = 0; k < mi->nop && !hit; k++) {
                int v = mi->op[k].v, a;
                if (o->vkind[v] == PX_R_PRED || o->phys[v] < 0)
                    continue;
                a = o->phys[v];
                if (a <= r1 && a + width(o->vkind[v]) - 1 >= r0)
                    hit = 1;
            }
            /* (a register written as such in the text) */
            for (q = mi->text; *q && !hit; q++)
                if (*q == 'R' && q[1] >= '0' && q[1] <= '9' && (q == mi->text || !(q[-1] >= 'A' && q[-1] <= 'Z'))) {
                    int r = atoi(q + 1);
                    if (r >= r0 && r <= r1)
                        hit = 1;
                }
            if (!strncmp(mi->text, "STL", 3) && (!ho_ldl(mi, "STL", &o2, &s2) || (o2 < off + sz && o2 + s2 > off)))
                hit = 1;
            if (hit)
                break;
            to = j;
            if (mi->label >= 0)
                break; /* (the block's first: the load takes its place, and its label) */
        }
        if (to == i)
            continue;
        ld = o->i[i];
        memmove(&o->i[to + 1], &o->i[to], (size_t)(i - to) * sizeof *o->i);
        o->i[to] = ld;
        if (o->i[to + 1].label >= 0) {
            o->i[to].label = o->i[to + 1].label;
            o->i[to + 1].label = -1;
        }
        nmv++;
        far += i - to;
    }
    if (getenv("PX_HOISTLOG"))
        fprintf(stderr, "hoist: %d loads from the frame stand earlier in their straight line, by %d instructions in all\n", nmv, far);
}

/* (ra_umdcheap: a uniform register that is written more than once goes out of the machine's registers as
   readily as one written once - see px_ra; ra_umdframe: one of them got a place in the frame so, and the
   run was given up) */
static int ra_umdcheap, ra_umdframe;

/* A store to a place in the frame that a later store in the same straight line overwrites whole, with nothing
   between that reads the frame there (nor a label, a branch, a call or a load from the frame by another base),
   goes: "MOV t, 0x7f; STL [s], t; @P0 LDG t; STL [s], t" stored the default and then what the guard left in t,
   in each of the five arms of the staging of ultra's conv kernels. PX_NOFRAMEDSE; PX_FRAMEDSELOG. */
static int fd_place(const char *t, long *off, long *sz)
{
    const char *p = strstr(t, "[R1");
    if (!p || (p[3] != '+' && p[3] != ']'))
        return 0;
    *off = p[3] == '+' ? strtol(p + 4, 0, 16) : 0;
    *sz = strstr(t, ".128") ? 16 : strstr(t, ".64") ? 8 : 4;
    return 1;
}

static void ra_framedse(struct px_mfunc *o)
{
    int i, j, n = 0, gone = 0;
    if (getenv("PX_NOFRAMEDSE"))
        return;
    for (i = 0; i < o->ni; i++) {
        struct px_minsn *a = &o->i[i];
        long off, sz, o2, s2;
        if (strncmp(a->text, "STL", 3) || !fd_place(a->text, &off, &sz))
            continue;
        for (j = i + 1; j < o->ni; j++) {
            const struct px_minsn *b = &o->i[j];
            int fp;
            if (b->label >= 0 || b->target >= 0 || strstr(b->text, "CALL") || !strncmp(b->text, "RET", 3) || !strncmp(b->text, "EXIT", 4) ||
                !strncmp(b->text, "BSYNC", 5) || !strncmp(b->text, "BSSY", 4) || !strncmp(b->text, "WARPSYNC", 8) || !strncmp(b->text, "BAR", 3))
                break;
            fp = (!strncmp(b->text, "LDL", 3) || !strncmp(b->text, "STL", 3)) ? fd_place(b->text, &o2, &s2) : 0;
            if ((!strncmp(b->text, "LDL", 3) || !strncmp(b->text, "STL", 3) || !strncmp(b->text, "LD.", 3) || !strncmp(b->text, "ST.", 3)) && !fp) {
                if (!strncmp(b->text, "LD", 2))
                    break; /* (another base: anywhere) */
                continue;
            }
            if (fp && !strncmp(b->text, "LDL", 3) && o2 < off + sz && off < o2 + s2)
                break;
            if (fp && !strncmp(b->text, "STL", 3) && b->guard < 0 && o2 <= off && off + sz <= o2 + s2) {
                a->text[0] = 0; /* (overwritten whole: it goes) */
                gone++;
                break;
            }
        }
    }
    for (i = 0; i < o->ni; i++)
        if (o->i[i].text[0] || o->i[i].label >= 0)
            { if (n != i) o->i[n] = o->i[i]; n++; }
    o->ni = n;
    if (getenv("PX_FRAMEDSELOG"))
        fprintf(stderr, "framedse: %s: %d stores to the frame went\n", o->f->name, gone);
}

/* A load from the frame into the machine registers that hold the same place already - loaded there before in the
   same straight line, nothing written to them since, nor stored to that place - goes. A value that went to the frame
   is loaded in front of each read, and two reads near each other loaded it twice into the same register: "LDL.64 R2,
   [R1]; LDG [R2.64+0x7800]; LDL.64 R2, [R1]", 57 such reloads of one pointer in winding's dgrad kernel
   (q2a78bac7414fecd2). PX_NORELOAD; PX_RELOADLOG. */
static void ra_reload(struct px_mfunc *o)
{
    enum { NH = 64 };
    long hoff[NH], hsz[NH];
    int hr[NH], nh = 0, i, k, n = 0, gone = 0;
    if (getenv("PX_NORELOAD"))
        return;
    for (i = 0; i < o->ni; i++) {
        struct px_minsn *mi = &o->i[i];
        long off, sz;
        int r0 = -1, r1 = -1, isld, j;
        const char *q;
        if (mi->label >= 0)
            nh = 0;
        if (!mi->text[0])
            continue;
        isld = ho_ldl(mi, "LDL", &off, &sz) && mi->nop == 1 && mi->guard < 0 && o->phys[mi->op[0].v] >= 0;
        if (isld) {
            r0 = o->phys[mi->op[0].v] + mi->op[0].half;
            r1 = r0 + (int)(sz / 4) - 1;
            for (k = 0; k < nh && !(hoff[k] == off && hsz[k] == sz && hr[k] == r0); k++)
                ;
            if (k < nh) {
                mi->text[0] = 0; /* (there already) */
                gone++;
                continue;
            }
        }
        /* what this writes: its registers no longer hold their places */
        for (j = 0; j < mi->nop; j++) {
            int v = mi->op[j].v, a, b;
            if (!mi->op[j].def || v < 0 || v >= o->nv || o->vkind[v] == PX_R_PRED || o->phys[v] < 0)
                continue;
            a = o->phys[v], b = a + width(o->vkind[v]) - 1;
            for (k = 0; k < nh; k++)
                if (hr[k] <= b && hr[k] + (int)(hsz[k] / 4) - 1 >= a)
                    hr[k] = hr[--nh], hoff[k] = hoff[nh], hsz[k] = hsz[nh], k--;
        }
        /* (a register written as such in the text: as if written) */
        for (q = mi->text; *q; q++)
            if (*q == 'R' && q[1] >= '0' && q[1] <= '9' && (q == mi->text || !(q[-1] >= 'A' && q[-1] <= 'Z'))) {
                int r = atoi(q + 1);
                for (k = 0; k < nh; k++)
                    if (r >= hr[k] && r <= hr[k] + (int)(hsz[k] / 4) - 1 && !(r == 1 && strstr(q, "1]") == q + 1))
                        hr[k] = hr[--nh], hoff[k] = hoff[nh], hsz[k] = hsz[nh], k--;
            }
        if (!strncmp(mi->text, "STL", 3) || !strncmp(mi->text, "ST.", 3) || strstr(mi->text, "CALL")) {
            long o2, s2;
            if (!strncmp(mi->text, "STL", 3) && ho_ldl(mi, "STL", &o2, &s2)) {
                for (k = 0; k < nh; k++)
                    if (hoff[k] < o2 + s2 && o2 < hoff[k] + hsz[k])
                        hr[k] = hr[--nh], hoff[k] = hoff[nh], hsz[k] = hsz[nh], k--;
            } else
                nh = 0; /* (a store elsewhere, maybe to the frame) */
        }
        if (isld && nh < NH)
            hoff[nh] = off, hsz[nh] = sz, hr[nh++] = r0;
        (void)r1;
        if (ends_block(mi))
            nh = 0;
    }
    for (i = 0; i < o->ni; i++)
        if (o->i[i].text[0] || o->i[i].label >= 0)
            { if (n != i) o->i[n] = o->i[i]; n++; }
    o->ni = n;
    if (getenv("PX_RELOADLOG"))
        fprintf(stderr, "reload: %s: %d loads from the frame went\n", o->f->name, gone);
}

/* Region spilling, first form: a register that goes to the frame and is alive at places where more registers
   are alive than the machine has (ra_try's ra_over) only within one straight stretch [a, b] - no label after a,
   no branch, none at b + 1 - that does not name it, is stored once in front of a and loaded once behind b, and
   keeps its machine register elsewhere, where it was stored behind each write and loaded in front of each
   read. ultra's forward conv kernel has all its places over the limit (by 1 to 5 registers) in one straight
   stretch of its products, and the values that went to the frame - the mask bytes of the staging, the tiles'
   flags - are read only outside it. PX_NOREGION; PX_REGIONLOG. Returns how many were so split (their slot
   is -1 then). */
static int ra_region(struct px_mfunc *o, const int *vict, int nvict, long *slot)
{
    int x, i, n = 0, nins = 0, ok;
    int *at = 0, *kind = 0, *vv = 0;
    struct px_minsn *nw;
    if (px_ra_noregion || getenv("PX_NOREGION") || !ra_over || ra_nover != o->ni)
        return 0;
    at = (int *)malloc((size_t)(2 * nvict + 2) * sizeof(int));
    kind = (int *)malloc((size_t)(2 * nvict + 2) * sizeof(int));
    vv = (int *)malloc((size_t)(2 * nvict + 2) * sizeof(int));
    for (x = 0; x < nvict; x++) {
        int v = vict[x], a = -1, b = -1, j, k, wd;
        if (v >= o->nv || slot[v] < 0 || slot[v] >= LDC_BASE || o->vkind[v] == PX_R_PRED)
            continue;
        wd = width(o->vkind[v]);
        if (wd > 2)
            continue;
        for (j = 0; j < ra_nsg; j++) {
            if (ra_sg[j].v != v)
                continue;
            for (i = ra_sg[j].s / 2; i <= ra_sg[j].e / 2 && i < o->ni; i++)
                if (ra_over[i]) {
                    if (a < 0 || i < a)
                        a = i;
                    if (i > b)
                        b = i;
                }
        }
        if (a < 0 || b + 1 >= o->ni || o->i[b + 1].label >= 0)
            continue;
        ok = 1;
        for (i = a; i <= b && ok; i++) {
            const struct px_minsn *mi = &o->i[i];
            if ((i > a && mi->label >= 0) || mi->target >= 0 || mi->guard == v)
                ok = 0;
            for (k = 0; k < mi->nop && ok; k++)
                if (mi->op[k].v == v)
                    ok = 0;
        }
        if (!ok)
            continue;
        at[nins] = a, kind[nins] = 0, vv[nins++] = v;
        at[nins] = b + 1, kind[nins] = 1, vv[nins++] = v;
        n++;
        if (getenv("PX_REGIONLOG"))
            fprintf(stderr, "region: %s: v%d in the frame over %d..%d only\n", o->f->name, v, a, b);
    }
    if (nins) {
        int n2 = 0, z;
        nw = (struct px_minsn *)malloc(((size_t)o->ni + (size_t)nins + 1) * sizeof *nw);
        for (i = 0; i < o->ni; i++) {
            struct px_minsn cur = o->i[i];
            int lab = cur.label;
            for (z = 0; z < nins; z++)
                if (at[z] == i) {
                    struct px_minsn *m = &nw[n2++];
                    int v = vv[z];
                    const char *w6 = width(o->vkind[v]) == 2 ? ".64" : "";
                    memset(m, 0, sizeof *m);
                    if (kind[z] == 0) {
                        if (slot[v])
                            sprintf(m->text, "STL%s [R1+0x%lx], \1%d", w6, slot[v], 0);
                        else
                            sprintf(m->text, "STL%s [R1], \1%d", w6, 0);
                    } else {
                        if (slot[v])
                            sprintf(m->text, "LDL%s \1%d, [R1+0x%lx]", w6, 0, slot[v]);
                        else
                            sprintf(m->text, "LDL%s \1%d, [R1]", w6, 0);
                        m->op[0].def = 1;
                    }
                    m->op[0].v = v;
                    m->nop = 1;
                    m->guard = m->target = -1;
                    m->label = lab;
                    lab = -1;
                    m->stmt = cur.stmt;
                }
            cur.label = lab;
            nw[n2++] = cur;
        }
        free(o->i);
        o->i = nw;
        o->ni = n2;
        for (z = 0; z < nins; z++)
            slot[vv[z]] = -1;
    }
    free(at), free(kind), free(vv);
    return n;
}

/* Zeroing, after the registers are given: a register made 0 by "MOV r, 0x0" or by a copy of one that holds 0 in
   the same straight line is "MOV r, RZ" (nothing to wait for), and two such next to each other that make the
   two halves of an even pair 0 are one "CS2R r, SRZ", as ptxas zeroes - ultra's weight-gradient kernel set its
   128 accumulators with one MOV of 0 and 127 copies of it, where ptxas has 64 CS2R. PX_NOZERO; PX_ZEROLOG. */
/* (whether an instruction reads or writes machine register r) */
static int ra_touches(const struct px_mfunc *o, const struct px_minsn *mi, int r)
{
    int k;
    for (k = 0; k < mi->nop; k++) {
        int p = o->phys[mi->op[k].v], w = width(o->vkind[mi->op[k].v]);
        if (p < 0 || o->vkind[mi->op[k].v] == PX_R_PRED)
            continue;
        if (mi->op[k].half)
            p += mi->op[k].half, w = 1;
        if (r >= p && r < p + w)
            return 1;
    }
    return 0;
}

static void ra_zero(struct px_mfunc *o, int *capv)
{
    unsigned char zero[260];
    int gz[260]; /* (made 0 under a guard: 1 + 2 * the predicate + its sense; PX_NOZEROG: not) */
    int i, n = 0, nmov = 0, npair = 0, ngz = 0, nfar = 0, zg = !getenv("PX_NOZEROG"), far = getenv("PX_ZEROFAR") ? atoi(getenv("PX_ZEROFAR")) : 64;
    if (getenv("PX_NOZERO"))
        return;
    memset(zero, 0, sizeof zero);
    memset(gz, 0, sizeof gz);
    for (i = 0; i < o->ni; i++) {
        struct px_minsn *mi = &o->i[i];
        int k, r;
        if (mi->label >= 0 || mi->target >= 0 || strstr(mi->text, "CALL") || !mi->text[0])
            memset(zero, 0, sizeof zero), memset(gz, 0, sizeof gz);
        /* (under a guard: "@P MOV r, 0x0", or a copy of what is 0 always or under the same guard, is "@P MOV r, RZ") */
        if (zg && mi->guard >= 0 && mi->label >= -1 && mi->nop >= 1 && (mi->op[0].def == 1 || mi->op[0].def == 4) && o->vkind[mi->op[0].v] != PX_R_PRED &&
            width(o->vkind[mi->op[0].v]) == 1 && !mi->op[0].half && (r = o->phys[mi->op[0].v]) >= 0 && r < 255) {
            int key = 1 + 2 * mi->guard + (mi->gneg != 0), s;
            int z = (mi->nop == 1 && (!strcmp(mi->text, "MOV \1" "0, 0x0") || !strcmp(mi->text, "MOV \1" "0, RZ"))) ||
                    (mi->nop == 2 && !strcmp(mi->text, "MOV \1" "0, \1" "1") && !mi->op[1].def && o->vkind[mi->op[1].v] != PX_R_PRED &&
                     (s = o->phys[mi->op[1].v]) >= 0 && s + mi->op[1].half < 255 && (zero[s + mi->op[1].half] || gz[s + mi->op[1].half] == key));
            if (z) {
                if (strcmp(mi->text, "MOV \1" "0, RZ"))
                    ngz++;
                strcpy(mi->text, "MOV \1" "0, RZ");
                mi->nop = 1;
                zero[r] = 0;
                gz[r] = key;
                continue;
            }
        }
        if (mi->guard < 0 && mi->label >= -1 && mi->nop >= 1 && mi->op[0].def && o->vkind[mi->op[0].v] != PX_R_PRED &&
            width(o->vkind[mi->op[0].v]) == 1 && !mi->op[0].half && (r = o->phys[mi->op[0].v]) >= 0 && r < 255) {
            int z = (mi->nop == 1 && (!strcmp(mi->text, "MOV \1" "0, 0x0") || !strcmp(mi->text, "MOV \1" "0, RZ"))) ||
                    (mi->nop == 2 && !strcmp(mi->text, "MOV \1" "0, \1" "1") && !mi->op[1].def && o->vkind[mi->op[1].v] != PX_R_PRED &&
                     o->phys[mi->op[1].v] >= 0 && o->phys[mi->op[1].v] + mi->op[1].half < 255 && zero[o->phys[mi->op[1].v] + mi->op[1].half]);
            if (z) {
                if (strcmp(mi->text, "MOV \1" "0, RZ"))
                    nmov++;
                strcpy(mi->text, "MOV \1" "0, RZ");
                mi->nop = 1;
                zero[r] = 1;
                continue;
            }
        }
        for (k = 0; k < mi->nop; k++)
            if (mi->op[k].def && o->vkind[mi->op[k].v] == PX_R_PRED) {
                int q;
                for (q = 0; q < 260; q++)
                    if (gz[q] && (gz[q] - 1) / 2 == mi->op[k].v)
                        gz[q] = 0;
            } else if (mi->op[k].def && (r = o->phys[mi->op[k].v]) >= 0) {
                int w = width(o->vkind[mi->op[k].v]), q;
                for (q = 0; q < w && r + q < 260; q++)
                    zero[r + q] = 0, gz[r + q] = 0;
            }
    }
    /* (pairs: the next or, PX_ZEROFAR (64) on in the same straight line, one that zeroes the other half under the
       same guard, when nothing between reads or writes that half - the attention kernels zero their 20
       accumulators between other work, never two in a row) */
    for (i = 0; i < o->ni; i++) {
        struct px_minsn *a = &o->i[i], *b = 0;
        int j, ra, rb = -1, lo;
        if (strcmp(a->text, "MOV \1" "0, RZ") || a->nop != 1 || (a->guard >= 0 && !zg))
            continue;
        ra = o->phys[a->op[0].v];
        for (j = i + 1; j < o->ni && j <= i + far; j++) {
            struct px_minsn *y = &o->i[j];
            int k, stop = 0;
            if (y->label >= 0 || y->target >= 0 || !y->text[0] || strstr(y->text, "CALL"))
                break;
            if (!strcmp(y->text, "MOV \1" "0, RZ") && y->nop == 1 && y->guard == a->guard && (a->guard < 0 || y->gneg == a->gneg) &&
                (o->phys[y->op[0].v] == (ra ^ 1)) && rb < 0) {
                b = y, rb = ra ^ 1;
                break;
            }
            if (ra_touches(o, y, ra ^ 1))
                break;
            if (a->guard >= 0)
                for (k = 0; k < y->nop; k++)
                    stop |= y->op[k].def && y->op[k].v == a->guard;
            if (stop)
                break;
            if (j == i + 1 && getenv("PX_NOZEROFAR"))
                break;
        }
        lo = ra < rb ? ra : rb;
        if (b) {
            if (b != a + 1)
                nfar++;
            {
                int v = o->nv;
                if (o->nv >= *capv) {
                    *capv = o->nv * 2 + 256;
                    o->vkind = (unsigned char *)realloc(o->vkind, (size_t)*capv);
                }
                o->phys = (int *)realloc(o->phys, ((size_t)o->nv + 1) * sizeof(int));
                o->vkind[v] = PX_R_B64;
                o->phys[v] = lo;
                o->nv++;
                strcpy(a->text, "CS2R \1" "0, SRZ");
                a->op[0].v = v;
                a->op[0].def = 1;
                a->op[0].half = 0;
                b->text[0] = 0;
                b->nop = 0;
                b->label = -1;
                npair++;
            }
        }
    }
    for (i = 0; i < o->ni; i++)
        if (o->i[i].text[0] || o->i[i].label >= 0)
            { if (n != i) o->i[n] = o->i[i]; n++; }
    o->ni = n;
    if (getenv("PX_ZEROLOG"))
        fprintf(stderr, "zero: %s: %d zeroings by RZ (%d under a guard), %d pairs as CS2R (%d not next to each other)\n", o->f->name, nmov, ngz, npair, nfar);
}

/* Pipes: a shift left by a number, "SHF.L.U32 d, a, k, RZ", is "IMAD.SHL.U32 d, a, 2^k, RZ" - the same result
   from the multiply-add pipe - where a straight stretch has more for the integer pipe (SHF, LOP3, IADD, LEA,
   SEL, ISETP, PRMT, ...) than for the multiply-add one (IMAD, FFMA, FMUL, FADD), until the two are even, as
   ptxas does: 49 IMAD.SHL.U32 in ultra's wgrad prep kernel, which unpacks fp4 with shifts and masks and has
   our 214 SHF and 239 LOP3 against ptxas's 150 and 177. PX_NOPIPE; PX_PIPELOG. */
static int pipe_of(const char *t)
{
    static const char *const alu[] = {"SHF", "LOP3", "IADD", "LEA", "SEL", "ISETP", "PRMT", "VIMNMX", "IABS", "FSEL", "FSETP", "FMNMX", "PLOP3", 0};
    static const char *const fma[] = {"IMAD", "FFMA", "FMUL", "FADD", 0};
    int k;
    for (k = 0; fma[k]; k++)
        if (!strncmp(t, fma[k], strlen(fma[k])))
            return 2;
    for (k = 0; alu[k]; k++)
        if (!strncmp(t, alu[k], strlen(alu[k])))
            return 1;
    return 0;
}

/* More of the integer work onto the multiply-add pipe, as ptxas does where the other pipe is the busier: a copy
   is IMAD.MOV.U32 d, RZ, RZ, a; a sum of two registers IMAD.IADD d, a, 0x1, b; LEA d, a, b, s is IMAD d, a, 2^s,
   b. nwc's fp8 weight gradient kernel has 4151 instructions for the ALU pipe and 760 for the other in its loop
   (ptxas 2985 and 941), and is that much slower. Each is kept only where it assembles. Only with PX_PIPE2: without
   it the fp8 stores were 3-4% faster and the rest within 1% (round 4) */
static int pipe_alt(struct px_mfunc *o, struct px_minsn *mi)
{
    char keep[PX_MTEXT], line[PX_MTEXT + 80];
    struct sass_insn si;
    const char *er, *t = mi->text;
    char *e;
    long k;
    int x;
    if (mi->nop < 2 || !mi->op[0].def)
        return 0;
    for (x = 0; x < mi->nop; x++)
        if (o->vkind[mi->op[x].v] == PX_R_PRED)
            return 0;
    strcpy(keep, t);
    if (!strcmp(t, "MOV \1" "0, \1" "1") && mi->nop == 2) {
        if (o->phys[mi->op[0].v] >= 0 && o->phys[mi->op[0].v] + mi->op[0].half == o->phys[mi->op[1].v] + mi->op[1].half)
            return 0; /* (a copy to itself, which goes) */
        strcpy(mi->text, "IMAD.U32 \1" "0, RZ, RZ, \1" "1");
    } else if (!strncmp(t, "MOV \1" "0, 0x", strlen("MOV \1" "0, 0x")) && mi->nop == 1) {
        sprintf(mi->text, "IMAD.MOV.U32 \1" "0, RZ, RZ, %s", t + strlen("MOV \1" "0, "));
    } else if (!strcmp(t, "IADD \1" "0, \1" "1, \1" "2") && mi->nop == 3) {
        strcpy(mi->text, "IMAD.IADD \1" "0, \1" "1, 0x1, \1" "2");
    } else if (!strncmp(t, "LEA \1" "0, \1" "1, \1" "2, 0x", strlen("LEA \1" "0, \1" "1, \1" "2, 0x")) && mi->nop == 3) {
        k = strtol(t + strlen("LEA \1" "0, \1" "1, \1" "2, "), &e, 16);
        if (*e || k < 1 || k > 30)
            return 0;
        sprintf(mi->text, "IMAD \1" "0, \1" "1, 0x%lx, \1" "2", 1L << k);
    } else
        return 0;
    px_mprint_phys(o, mi, line);
    if (!px_asm(line, 0, &si, &er)) {
        if (getenv("PX_PIPELOG"))
            fprintf(stderr, "pipe: no form for %s (%s)\n", line, er);
        strcpy(mi->text, keep);
        return 0;
    }
    return 1;
}

static void ra_pipe(struct px_mfunc *o)
{
    int a = 0, b, i, nconv = 0;
    if (getenv("PX_NOPIPE"))
        return;
    while (a < o->ni) {
        int na = 0, nf = 0;
        for (b = a; b < o->ni; b++) {
            if (b > a && o->i[b].label >= 0)
                break;
            if (o->i[b].text[0])
                na += pipe_of(o->i[b].text) == 1, nf += pipe_of(o->i[b].text) == 2;
            if (o->i[b].target >= 0) {
                b++;
                break;
            }
        }
        for (i = a; i < b && na > nf; i++) {
            struct px_minsn *mi = &o->i[i];
            char *e;
            long k;
            if (strncmp(mi->text, "SHF.L.U32 \1" "0, \1" "1, 0x", 18)) {
                if (getenv("PX_PIPE2") && pipe_alt(o, mi))
                    na--, nf++, nconv++;
                continue;
            }
            k = strtol(mi->text + 18, &e, 16);
            if (strcmp(e, ", RZ") || k < 1 || k > 30)
                continue;
            {
                /* (only where the machine has the form: a factor of 0x10000 and more has no encoding here -
                   ultra's wgrad prep kernel with its logic operations joined shifted by 16 and px_asm refused it,
                   and a kernel our code cannot assemble stops the program) */
                char keep[PX_MTEXT], line[PX_MTEXT + 80];
                struct sass_insn si;
                const char *er;
                strcpy(keep, mi->text);
                sprintf(mi->text, "IMAD.SHL.U32 \1" "0, \1" "1, 0x%lx, RZ", 1L << k);
                px_mprint_phys(o, mi, line);
                if (!px_asm(line, 0, &si, &er)) {
                    strcpy(mi->text, keep);
                    continue;
                }
            }
            na--, nf++, nconv++;
        }
        a = b;
    }
    if (getenv("PX_PIPELOG"))
        fprintf(stderr, "pipe: %s: %d shifts on the multiply-add pipe\n", o->f->name, nconv);
}

/* Uniform values that loops read, put in uniform registers before any register is short (PX_URPRO): a value written
   once, outside a loop, by what computes from uniform values only (uniform()), and read at least twice inside it,
   each time by an instruction that may take a uniform register there in place of a register (uf_try's: the second
   source of FFMA, FADD, FMUL, IADD, IMAD, ISETP, SEL, LOP3, LEA, VIMNMX), once. ptxas computes such values on the
   uniform datapath and reads them as "FADD R6, R6, UR5": a register-file read fewer for each, which an SM issuing
   independent arithmetic every cycle has as its limit (bench/gpu/lat thr_fadd, sm_120: 2.8 per clock per SM with
   the register, 6.0 ptxas's). Goes as a spilled value does - R2UR behind the write, a copy in front of each reader -
   and ra_urfold takes the copies into the readers. At most PX_URPRO's number of them (default 16), the most read
   first. Returns how many, in *out. */
static int ur_foldable(const char *t)
{
    static const char *const ok[] = {"FFMA ", "FFMA.FTZ ", "FADD ", "FADD.FTZ ", "FMUL ", "FMUL.FTZ ", "IADD ", "IMAD ", "IMAD.WIDE ", "IMAD.WIDE.U32 ",
                                     "IMAD.HI ", "IMAD.HI.U32 ", "ISETP.", "SEL ", "LOP3.LUT ", "LEA ", "VIMNMX.S32 ", "VIMNMX.U32 ", 0};
    int k;
    for (k = 0; ok[k]; k++)
        if (!strncmp(t, ok[k], strlen(ok[k])))
            return 1;
    return 0;
}

static int ur_pro(const struct px_mfunc *o, const unsigned char *unif, int nunif, const unsigned char *nospill, int nns, int **out)
{
    int nv = o->nv, ni = o->ni, i, k, n = 0, lim = getenv("PX_URPRO") ? atoi(getenv("PX_URPRO")) : 0;
    int *lab, *def, *nin, *bad, *c;
    unsigned char *inl;
    *out = 0;
    if (lim <= 0) return 0;
    if (lim == 1) lim = 16;
    lab = (int *)malloc(((size_t)o->nlab + 1) * sizeof(int));
    for (i = 0; i < o->nlab; i++) lab[i] = -1;
    for (i = 0; i < ni; i++)
        if (o->i[i].label >= 0 && o->i[i].label < o->nlab) lab[o->i[i].label] = i;
    /* (the innermost loop around each place: the latest label a branch further down goes back to) */
    inl = (unsigned char *)calloc((size_t)ni + 1, 1);
    def = (int *)malloc(((size_t)nv + 1) * sizeof(int));
    nin = (int *)calloc((size_t)nv + 1, sizeof(int));
    bad = (int *)calloc((size_t)nv + 1, sizeof(int));
    for (i = 0; i < nv; i++) def[i] = -1;
    {
        int *head = (int *)malloc(((size_t)ni + 1) * sizeof(int));
        for (i = 0; i < ni; i++) head[i] = -1;
        for (i = 0; i < ni; i++)
            if (o->i[i].target >= 0 && o->i[i].target < o->nlab && lab[o->i[i].target] >= 0 && lab[o->i[i].target] <= i)
                for (k = lab[o->i[i].target]; k <= i; k++)
                    if (head[k] < lab[o->i[i].target]) head[k] = lab[o->i[i].target], inl[k] = 1;
        for (i = 0; i < ni; i++)
            for (k = 0; k < o->i[i].nop; k++) {
                int v = o->i[i].op[k].v;
                if (v < 0 || v >= nv) continue;
                if (o->i[i].op[k].def) {
                    if (def[v] >= 0 || o->i[i].guard >= 0) bad[v] = 1;
                    def[v] = i;
                }
            }
        for (i = 0; i < ni; i++)
            for (k = 0; k < o->i[i].nop; k++) {
                int v = o->i[i].op[k].v, q, cnt = 0;
                if (v < 0 || v >= nv || o->i[i].op[k].def) continue;
                for (q = 0; q < o->i[i].nop; q++) cnt += o->i[i].op[q].v == v;
                if (!ur_foldable(o->i[i].text) || cnt != 1 || o->i[i].op[k].half || k == 0) bad[v] = 1;
                else if (inl[i] && def[v] >= 0 && def[v] < head[i]) nin[v]++;
            }
        free(head);
    }
    c = (int *)malloc(((size_t)nv + 1) * sizeof(int));
    for (i = 0; i < nv && i < nunif; i++)
        if (unif[i] == 1 && !bad[i] && nin[i] >= 2 && def[i] >= 0 && width(o->vkind[i]) == 1 && o->vkind[i] != PX_R_PRED && !(i < nns && nospill[i]))
            c[n++] = i;
    for (i = 1; i < n; i++)
        for (k = i; k > 0 && nin[c[k]] > nin[c[k - 1]]; k--) {
            int t = c[k];
            c[k] = c[k - 1], c[k - 1] = t;
        }
    if (n > lim) n = lim;
    if (getenv("PX_URLOG")) fprintf(stderr, "urpro: %d uniform values read in loops go to uniform registers\n", n);
    free(lab), free(inl), free(def), free(nin), free(bad);
    if (!n) {
        free(c);
        return 0;
    }
    *out = c;
    return n;
}

static int ra_stall(void)
{
    const char *e = getenv("PX_RASTALL");
    return e && atoi(e) > 0 ? atoi(e) : 200;
}
static int ra_run(struct px_mfunc *o, const char **err, int ncache)
{
    unsigned char *nospill = 0;
    int nns = 0, *vict = 0, nvict, round, capv = 0, pro = 0, rok;
    int least = 0x7fffffff, still = 0; /* (the fewest victims of any round so far, and the rounds since) */
    long *slot = 0; /* of a register in memory: its place from R1, else -1 */
    long top = o->frame;
    unsigned char *unif, *cheap;
    long *b0;
    int nunif, nextur = 0;
    unsigned char urused[80];
    memset(urused, 0, sizeof urused);
    ra_umdframe = 0;
    o->phys = 0;
    sync_points(o);
    unif = uniform(o);
    b0 = bank0(o);
    nunif = o->nv;
    {
        unsigned char *ch_ = (unsigned char *)calloc((size_t)nunif + 1, 1);
        int v_;
        for (v_ = 0; v_ < nunif; v_++)
            ch_[v_] = (unsigned char)(((ra_umdcheap ? unif[v_] != 0 : unif[v_] == 1) && !getenv("PX_NOUR")) || (b0[v_] >= 0 && !getenv("PX_NOLDCR"))); /* (not what is written more than once: a loop's counter would go first) */
        cheap = ch_;
        ra_cheap = ch_;
        ra_ncheap = nunif;
        ra_cheapf = (getenv("PX_RACHEAP") ? atoi(getenv("PX_RACHEAP")) : 10) / 100.0;
    }
    /* (the register of a pack stays out of the frame, and so do the pack's own) */
    nns = o->nv;
    nospill = (unsigned char *)calloc((size_t)nns + 1, 1);
    for (round = 0; round < o->npack; round++)
        nospill[o->pack[round].g] = 1;
    for (round = 0; round < 40000; round++) {
        struct px_minsn *ni;
        int i, k, n = 0, x, nv0 = o->nv;
        /* Of the values in the frame, the last few that this straight line loaded or stored and the
           registers they are in: read again from there (cv the value, ct its register; the oldest goes). */
        int cv[16], ct[16], nc = 0;
        free(vict);
        px_ra_forget(); /* (ra_region reads only this round's ra_try: ur_pro's round has none) */
        if (round == 0)
            ra_gap0 = 0;
        pro = round == 0 ? ur_pro(o, unif, nunif, nospill, nns, &vict) : 0;
        if (pro) nvict = pro;
        rok = -1;
        if (!pro && round == 0 && !getenv("PX_RAGAP") && !getenv("PX_NOGAP0") && !ra_try(o, err, nospill, nns, &vict, &nvict) && nvict > 0) {
            /* (a gap after each register's last reader spreads the registers out, and where they are short what
               is wanted four in a row (a vector load's) finds no place: nwc's f32 weight gradient put 148 words
               in the frame with it and 4 without, 1.3 times faster. The registers lowest first, where that puts
               fewer in memory; PX_NOGAP0) */
            int *v1 = vict, n1 = nvict, r2;
            /* (ra_try is the same for the same function and ra_gap0: the try kept is not made a third time below - what it
               left is kept: o->phys, o->nregs, ra_over and ra_sg, the victims and *err with its text; a seventh of ra_try's
               time) */
            int *ph1 = (int *)malloc(((size_t)o->nv + 1) * sizeof(int)), nr1 = o->nregs, no1 = ra_nover, ns1 = ra_nsg;
            unsigned char *ov1 = ra_over;
            struct sg *sg1 = ra_sg;
            const char *e1 = *err;
            char et1[256];
            int et1ok = !e1 || strlen(e1) < sizeof et1;
            if (et1ok && e1)
                strcpy(et1, e1);
            memcpy(ph1, o->phys, ((size_t)o->nv + 1) * sizeof(int));
            ra_over = 0, ra_sg = 0;
            vict = 0;
            ra_gap0 = 1;
            if (!(r2 = ra_try(o, err, nospill, nns, &vict, &nvict)) && nvict >= n1) {
                ra_gap0 = 0;
                free(vict);
                vict = 0;
                if (et1ok && *err == e1 && (!e1 || !strcmp(e1, et1))) {
                    /* (the first try's again) */
                    free(o->phys), o->phys = ph1, ph1 = 0;
                    o->nregs = nr1;
                    free(ra_over), ra_over = ov1, ra_nover = no1, ov1 = 0;
                    free(ra_sg), ra_sg = sg1, ra_nsg = ns1, sg1 = 0;
                    vict = v1, nvict = n1, v1 = 0;
                    rok = 0;
                }
            } else {
                free(v1), v1 = 0;
                rok = r2 != 0;
            }
            if (v1)
                free(v1);
            free(ph1), free(ov1), free(sg1);
        }
        if (!pro && (rok >= 0 ? rok : ra_try(o, err, nospill, nns, &vict, &nvict))) {
            /* copies of a register to itself go */
            int j, n2 = 0;
            ra_hoist(o, &capv, &top);
            ra_urfold(o);
            ra_ldlup(o);
            ra_framedse(o);
            ra_reload(o);
            ra_zero(o, &capv);
            ra_pipe(o);
            ra_xcall(o, &top);
            if (getenv("PX_DBGODD"))
                for (j = 0; j < o->ni; j++) {
                    int q_;
                    for (q_ = 0; q_ < o->i[j].nop; q_++) {
                        int v_ = o->i[j].op[q_].v;
                        if (width(o->vkind[v_]) >= 2 && o->vkind[v_] != PX_R_PRED && (o->phys[v_] % 2 || o->phys[v_] < 2))
                            fprintf(stderr, "odd: insn %d op %d v%d kind %d phys %d: %s\n", j, q_, v_, o->vkind[v_], o->phys[v_], o->i[j].text);
                    }
                }
            for (j = 0; j < o->ni; j++) {
                const struct px_minsn *mi = &o->i[j];
                int src = mi->nop == 2 ? copy_of(mi, mi->op[0].v) : -1;
                if (src >= 0 && o->phys[src] >= 0 && o->phys[src] == o->phys[mi->op[0].v] && width(o->vkind[src]) == width(o->vkind[mi->op[0].v]) &&
                    o->vkind[src] != PX_R_PRED && mi->label < 0 && mi->target < 0)
                    continue;
                /* (and of 32 bits to themselves, halves of wider registers too) */
                if (mi->nop == 2 && !strcmp(mi->text, "MOV \1" "0, \1" "1") && mi->guard < 0 && mi->label < 0 && mi->target < 0 && mi->op[0].def &&
                    !mi->op[1].def && o->vkind[mi->op[0].v] != PX_R_PRED && o->vkind[mi->op[1].v] != PX_R_PRED &&
                    o->phys[mi->op[0].v] >= 0 && o->phys[mi->op[0].v] + mi->op[0].half == o->phys[mi->op[1].v] + mi->op[1].half)
                    continue;
                /* (a predicate's copy to itself, "PLOP3.LUT P3, PT, P3, PT, PT, 0x80, 0x8": 80 in nwc's mxf4 forward conv,
                   the front end's "mov.pred %p16, %p0" in front of each guarded store; PX_NOPSELF) */
                if (mi->nop == 2 && !strcmp(mi->text, "PLOP3.LUT \1" "0, PT, \1" "1, PT, PT, 0x80, 0x8") && mi->guard < 0 && mi->label < 0 &&
                    mi->target < 0 && mi->op[0].def == 1 && !mi->op[1].def && o->phys[mi->op[0].v] >= 0 &&
                    o->phys[mi->op[0].v] == o->phys[mi->op[1].v] && !getenv("PX_NOPSELF"))
                    continue;
                o->i[n2++] = *mi;
            }
            o->ni = n2;
            if (getenv("PX_NOPS")) {
                /* (a NOP after every instruction: the time it adds counts the instructions that run) */
                struct px_minsn *w = (struct px_minsn *)malloc(((size_t)n2 * 2 + 1 + 70000) * sizeof *w);
                int n3 = 0, nfo = 0;
                for (j = 0; j < n2; j++) {
                    w[n3++] = o->i[j];
                    /* (PX_NOPS=a-b: only after the instructions of the statements on lines a to b) */
                    /* (PX_NOPF: only in front of what reads or writes the frame - behind a load the NOP's
                       cycle is one the next instruction waits anyway) */
                    if (getenv("PX_NOPF")) {
                        /* (PX_NOPF=a-b: only the frame operations a to b - 1 of the kernel, counted from 0;
                           PX_NOPK: so many NOPs for one) */
                        const char *fr = getenv("PX_NOPF");
                        int kx, kn = getenv("PX_NOPK") ? atoi(getenv("PX_NOPK")) : 1;
                        /* (PX_NOPB=text: in front of the instructions that begin so instead, or of those under
                           a guard that branch for "@"; PX_NOPBRA: a branch to the NOP for the first NOP) */
                        const char *pb = getenv("PX_NOPB"), *pa = getenv("PX_NOPA");
                        if (j + 1 >= n2)
                            continue;
                        /* (PX_NOPA=text: behind the instructions that begin so - where the next one waits for
                           what such a one loads or computes, the NOPs cost nothing, and that is how long it waits) */
                        if (pa ? strncmp(o->i[j].text, pa, strlen(pa)) != 0 : pb ? (pb[0] == '@' ? !(o->i[j + 1].guard >= 0 && o->i[j + 1].target >= 0) : strncmp(o->i[j + 1].text, pb, strlen(pb)) != 0)
                               : (strncmp(o->i[j + 1].text, "LDL", 3) && strncmp(o->i[j + 1].text, "STL", 3)))
                            continue;
                        /* (PX_NOPS=a-b with it: only in front of the statements on lines a to b) */
                        if (strchr(getenv("PX_NOPS"), '-') &&
                            !(o->i[j + 1].stmt >= 0 && o->i[j + 1].stmt < o->f->nst && o->f->st[o->i[j + 1].stmt].line >= atol(getenv("PX_NOPS")) &&
                              o->f->st[o->i[j + 1].stmt].line <= atol(strchr(getenv("PX_NOPS"), '-') + 1)))
                            continue;
                        nfo++;
                        if (strchr(fr, '-') && (nfo - 1 < atoi(fr) || nfo - 1 >= atoi(strchr(fr, '-') + 1)))
                            continue;
                        if (getenv("PX_NOPLOG"))
                            fprintf(stderr, "frame op %d line %ld: %s\n", nfo - 1, o->i[j + 1].stmt >= 0 && o->i[j + 1].stmt < o->f->nst ? o->f->st[o->i[j + 1].stmt].line : -1L, o->i[j + 1].text);
                        for (kx = 0; kx < kn && n3 < n2 + j + 69000; kx++) {
                            memset(&w[n3], 0, sizeof *w);
                            strcpy(w[n3].text, "NOP");
                            w[n3].guard = w[n3].label = w[n3].target = -1;
                            w[n3].stmt = o->i[j].stmt;
                            /* (PX_NOPSY: an empty region, BSSY to the BSYNC behind it, for the two) */
                            if (getenv("PX_NOPSY") && kx == 0 && kn > 1) {
                                strcpy(w[n3].text, "BSSY.RECONVERGENT B6,");
                                w[n3].target = o->nlab;
                                n3++;
                                memset(&w[n3], 0, sizeof *w);
                                strcpy(w[n3].text, "BSYNC.RECONVERGENT B6");
                                w[n3].guard = w[n3].target = -1;
                                w[n3].label = o->nlab++;
                                w[n3].stmt = o->i[j].stmt;
                                n3++;
                                kx++;
                                continue;
                            }
                            if (getenv("PX_NOPBRA") && kx == 0 && kn > 1) {
                                strcpy(w[n3].text, "BRA");
                                w[n3].target = o->nlab;
                                n3++;
                                memset(&w[n3], 0, sizeof *w);
                                strcpy(w[n3].text, "NOP");
                                w[n3].guard = w[n3].target = -1;
                                w[n3].label = o->nlab++;
                                w[n3].stmt = o->i[j].stmt;
                                n3++;
                                kx++;
                                continue;
                            }
                            /* (PX_NOPDUP: the frame operation itself once more, where it has no label) */
                            if (getenv("PX_NOPDUP") && o->i[j + 1].label < 0 && (getenv("PX_NOPDUP")[0] == '2' || !strncmp(o->i[j + 1].text, "LDL", 3)))
                                w[n3] = o->i[j + 1];
                            n3++;
                        }
                        continue;
                    }
                    if (o->i[j].text[0] && (!strchr(getenv("PX_NOPS"), '-') ||
                                            (o->i[j].stmt >= 0 && o->i[j].stmt < o->f->nst && o->f->st[o->i[j].stmt].line >= atol(getenv("PX_NOPS")) &&
                                             o->f->st[o->i[j].stmt].line <= atol(strchr(getenv("PX_NOPS"), '-') + 1)))) {
                        memset(&w[n3], 0, sizeof *w);
                        strcpy(w[n3].text, "NOP");
                        w[n3].guard = w[n3].label = w[n3].target = -1;
                        w[n3].stmt = o->i[j].stmt;
                        n3++;
                    }
                }
                free(o->i);
                o->i = w;
                o->ni = n3;
            }
            if (getenv("PX_LINELOG")) /* (of each instruction, in the order they are written: its statement's line) */
                for (j = 0; j < o->ni; j++)
                    if (o->i[j].text[0])
                        fprintf(stderr, "L %ld %.12s\n", o->i[j].stmt >= 0 && o->i[j].stmt < o->f->nst ? o->f->st[o->i[j].stmt].line : -1L, o->i[j].text);
            o->frame = (top + 15) / 16 * 16;
            if (getenv("PX_RACHECK"))
                ra_check(o);
            free(b0);
            free(unif);
            free(cheap);
            ra_cheap = 0;
            ra_ncheap = 0;
            free(nospill);
            free(slot);
            free(vict);
            return 1;
        }
        if (!nvict)
            break;
        slot = (long *)realloc(slot, (size_t)(nv0 + 1) * sizeof *slot);
        for (i = 0; i < nv0; i++)
            slot[i] = -1;
        /* (the uniform registers go to the values read at most places: with more such values than registers -
           ufsm's forward kernels have some 60, since what they read from shared memory behind the barrier
           counts - the ones in the frame are then the ones loaded least. PX_NOURSORT: as they come) */
        if (!getenv("PX_NOURSORT") && nvict > 1) {
            int *nrd = (int *)calloc((size_t)nv0 + 1, sizeof(int)), y, t_;
            for (i = 0; i < o->ni; i++)
                for (k = 0; k < o->i[i].nop; k++)
                    if (!o->i[i].op[k].def && o->i[i].op[k].v < nv0)
                        nrd[o->i[i].op[k].v]++;
            for (x = 1; x < nvict; x++)
#define UR_KEY(v_) (((v_) < nunif && unif[v_] == 2 && !getenv("PX_UMDSORT") ? 0L : 1L << 24) + nrd[v_]) /* (what is written more than once comes last: it is also written back each time) */
                for (y = x; y > 0 && UR_KEY(vict[y]) > UR_KEY(vict[y - 1]); y--)
                    t_ = vict[y], vict[y] = vict[y - 1], vict[y - 1] = t_;
            free(nrd);
        }
        for (x = 0; x < nvict; x++) {
            long sz = width(o->vkind[vict[x]]) * 4;
            /* (a parameter that finds no uniform register is read from the bank again: a load that is
               waited for, where the uniform register is a MOV away. PX_LDCFIRST: the bank first) */
            if (getenv("PX_LDCFIRST") && !getenv("PX_NOLDCR") && vict[x] < nunif && b0[vict[x]] >= 0) {
                slot[vict[x]] = LDC_BASE + b0[vict[x]];
                continue;
            }
            /* (a pair of them begins at an even one, as ptxas's all do: an odd one is no instruction) */
            if (!getenv("PX_NOUR") && vict[x] < nunif && unif[vict[x]]) {
                /* (UR16 to UR62 first, then UR12 to UR15 and UR0 to UR3, which nothing else here names: UR4 and
                   UR5 are the descriptor of global memory, UR6, UR8, UR10 and UR11 instruction selection's) */
                int wd_ = width(o->vkind[vict[x]]), r_ = -1, c_;
                for (c_ = 0; c_ < 55 && r_ < 0; c_++) {
                    int u_ = c_ < 47 ? UR_FIRST + c_ : c_ < 51 ? 12 + (c_ - 47) : c_ - 51;
                    if (getenv("PX_URHIGH") && c_ >= 47)
                        break;
                    if (wd_ > 2 || (wd_ == 2 && ((u_ & 1) || u_ == UR_LAST || urused[u_ + 1])) || urused[u_])
                        continue;
                    if (o->nselur > 3 && u_ + (wd_ == 2) > UR_LAST - (o->nselur - 3)) /* (instruction selection's: px_selur) */
                        continue;
                    r_ = u_;
                }
                if (r_ >= 0) {
                    urused[r_] = 1;
                    if (wd_ == 2)
                        urused[r_ + 1] = 1;
                    slot[vict[x]] = UR_BASE + 4 * r_;
                    nextur++;
                    continue;
                }
            }
            if (!getenv("PX_NOLDCR") && vict[x] < nunif && b0[vict[x]] >= 0) {
                slot[vict[x]] = LDC_BASE + b0[vict[x]];
                continue;
            }
            top = (top + sz - 1) / sz * sz;
            slot[vict[x]] = top;
            top += sz;
        }
        (void)ra_region(o, vict, nvict, slot); /* (before ra_remat, which adds instructions: ra_over is by place) */
        nvict = ra_remat(o, vict, nvict, slot, nv0, &capv);
        if (ra_umdcheap == 1) {
            for (x = 0; x < nvict; x++)
                if (vict[x] < nunif && unif[vict[x]] == 2 && slot[vict[x]] >= 0 && slot[vict[x]] < LDC_BASE)
                    ra_umdframe++;
            if (ra_umdframe)
                break; /* (px_ra runs it again without) */
        }
        /* (each round puts what found no register in the frame, and in the end all fits. One of nwc's random kernels never
           did (tests/pxstall): 20 values into the frame in every round, for ever, and a compile that hangs says nothing.
           PX_RASTALL rounds without fewer victims than any round before (default 200; of 6000 kernels of nwc's the longest
           such run is 87): given up, with an error. px_cc tries the function another way then, and says so where none fits) */
        if (nvict < least)
            least = nvict, still = 0;
        else if (++still >= ra_stall()) {
            static char ebuf[256];
            sprintf(ebuf, "%.100s: the registers do not fit: %d values into the frame in round %d still, never fewer than %d", o->f ? o->f->name : "?", nvict, round, least);
            *err = ebuf;
            if (getenv("PX_SPILLLOG")) fprintf(stderr, "px: %s\n", ebuf);
            break;
        }
        if (getenv("PX_URLOG")) {
            int nu_ = 0, nf_ = 0, nuf = 0;
            for (x = 0; x < nvict; x++) {
                if (slot[vict[x]] >= UR_BASE) nu_++; else { nf_++; if (vict[x] < nunif && unif[vict[x]]) nuf++; }
            }
            fprintf(stderr, "round %d: %d victims: %d to uniform registers, %d to the frame (%d of them uniform); %d so far\n", round, nvict, nu_, nf_, nuf, nextur);
        }
        if (getenv("PX_SPILLLOG")) /* (what goes to the frame: its first writer, the writes and reads) */
            for (x = 0; x < nvict; x++) {
                int nd_ = 0, nu_ = 0, fd = -1, q;
                for (i = 0; i < o->ni; i++)
                    for (q = 0; q < o->i[i].nop; q++)
                        if (o->i[i].op[q].v == vict[x]) {
                            if (o->i[i].op[q].def) {
                                nd_++;
                                if (fd < 0)
                                    fd = i;
                            } else
                                nu_++;
                        }
                fprintf(stderr, "spill v%d %d defs %d uses first %d: %.40s\n", vict[x], nd_, nu_, fd, fd >= 0 ? o->i[fd].text : "");
            }
        /* every instruction that names one: a register of its own, loaded before and stored after */
        ni = (struct px_minsn *)malloc(((size_t)o->ni * 3 + 16) * sizeof *ni);
        nc = 0;
        for (i = 0; i < o->ni; i++) {
            struct px_minsn cur = o->i[i];
            int nafter = 0, done[PX_MAXOPS], nd = 0;
            struct px_minsn post[PX_MAXOPS];
            if (cur.label >= 0)
                nc = 0;
            /* (a MOV to or from one of them, a half of it too, is the store or the load itself: of the 32 bits
               it moves, at their place in the slot) */
            if (!getenv("PX_RA0") && cur.guard < 0 && cur.label < 0 && cur.target < 0 && cur.nop >= 1 && cur.nop <= 2 && cur.op[0].def &&
                o->vkind[cur.op[0].v] != PX_R_PRED &&
                (!strncmp(cur.text, "MOV \1" "0, ", 8) || !strcmp(cur.text, "MOV.64 \1" "0, \1" "1")) &&
                (cur.nop == 1 ? !strchr(cur.text + 6, '\1') : !strcmp(strchr(cur.text, ',') + 2, "\1" "1") && !cur.op[1].def && o->vkind[cur.op[1].v] != PX_R_PRED)) {
                int all = cur.text[3] == '.', d = cur.op[0].v, sv = cur.nop == 2 ? cur.op[1].v : -1;
                int dv = d < nv0 && slot[d] >= 0, ss = sv >= 0 && sv < nv0 && slot[sv] >= 0, cs = -1;
                const char *w6 = all ? ".64" : "";
                for (k = 0; ss && k < nc; k++)
                    if (cv[k] == sv)
                        cs = k;
                if (cs >= 0 && !dv)
                    ss = 0; /* (it is in a register: the copy stays, from there) */
                if ((dv || ss) && (!all || (width(o->vkind[d]) == 2 && width(o->vkind[sv]) == 2 && !cur.op[0].half && !cur.op[1].half))) {
                    struct px_mop src;
                    struct px_minsn *m;
                    long at;
                    memset(&src, 0, sizeof src);
                    if (ss && cs >= 0) {
                        src = cur.op[1];
                        src.v = ct[cs];
                    } else if (ss) { /* the load: into the copy's own register, or one for the store */
                        at = slot[sv] + 4 * cur.op[1].half;
                        m = &ni[n++];
                        memset(m, 0, sizeof *m);
                        if (at)
                            sprintf(m->text, "LDL%s \1%d, [R1+0x%lx]", w6, 0, at);
                        else
                            sprintf(m->text, "LDL%s \1%d, [R1]", w6, 0);
                        if (dv) {
                            m->op[0].v = newvreg(o, all ? PX_R_B64 : PX_R_B32, &capv);
                            m->op[0].def = 1;
                        } else {
                            m->op[0] = cur.op[0];
                            if (!all && wide(o->vkind[d]) && cur.op[0].def == 1)
                                m->op[0].def = 3;
                        }
                        src = m->op[0];
                        src.def = 0;
                        m->nop = 1;
                        m->guard = m->label = m->target = -1;
                        m->stmt = cur.stmt;
                    } else if (sv >= 0)
                        src = cur.op[1];
                    else { /* (a constant: into a register first) */
                        m = &ni[n++];
                        *m = cur;
                        m->op[0].v = newvreg(o, PX_R_B32, &capv);
                        m->op[0].def = 1;
                        m->op[0].half = 0;
                        src = m->op[0];
                        src.def = 0;
                    }
                    if (dv) {
                        at = slot[d] + 4 * cur.op[0].half;
                        m = &ni[n++];
                        memset(m, 0, sizeof *m);
                        if (at)
                            sprintf(m->text, "STL%s [R1+0x%lx], \1%d", w6, at, 0);
                        else
                            sprintf(m->text, "STL%s [R1], \1%d", w6, 0);
                        m->op[0] = src;
                        m->nop = 1;
                        m->guard = m->label = m->target = -1;
                        m->stmt = cur.stmt;
                        for (k = 0; k < nc; k++)
                            if (cv[k] == d) {
                                cv[k] = cv[nc - 1];
                                ct[k] = ct[--nc];
                                break;
                            }
                        /* (a register of its own made here holds what was stored: what reads d next in this
                           straight line reads it there - "MOV d, 0x7f" in front of "@P0 LDG d" was a store,
                           a load of the same and the load under the guard. PX_NOMOVCACHE) */
                        if (ncache > 0 && src.v >= nv0 && !all && !cur.op[0].half && width(o->vkind[d]) == 1 && !getenv("PX_NOMOVCACHE")) {
                            if (nc == ncache) {
                                memmove(cv, cv + 1, (size_t)(nc - 1) * sizeof *cv);
                                memmove(ct, ct + 1, (size_t)(nc - 1) * sizeof *ct);
                                nc--;
                            }
                            cv[nc] = d;
                            ct[nc++] = src.v;
                        }
                    }
                    continue;
                }
            }
            for (k = 0; k < cur.nop; k++) {
                int v = cur.op[k].v, q, rd = 0, wr = 0, t, wd64;
                if (v >= nv0 || slot[v] < 0)
                    continue;
                for (q = 0; q < nd && done[q] != v; q++)
                    ;
                if (q < nd)
                    continue;
                done[nd++] = v;
                wd64 = wide(o->vkind[v]);
                for (q = 0; q < cur.nop; q++)
                    if (cur.op[q].v == v) {
                        if (cur.op[q].def) {
                            wr = 1;
                            if (cur.guard >= 0 || cur.op[q].def == 3 || (cur.op[q].def == 1 && wd64 && (cur.op[q].half || !strncmp(cur.text, "MOV \1", 5))))
                                rd = 1;
                        } else
                            rd = 1;
                    }
                {
                    int ci = -1;
                    for (q = 0; q < nc; q++)
                        if (cv[q] == v)
                            ci = q;
                    if (rd && ci >= 0) {
                        t = ct[ci];
                        rd = 0;
                    } else
                        t = newvreg(o, o->vkind[v], &capv);
                    if (ci >= 0) {
                        memmove(cv + ci, cv + ci + 1, (size_t)(nc - ci - 1) * sizeof *cv);
                        memmove(ct + ci, ct + ci + 1, (size_t)(nc - ci - 1) * sizeof *ct);
                        nc--;
                    }
                    if (ncache > 0) {
                        if (nc == ncache) {
                            memmove(cv, cv + 1, (size_t)(nc - 1) * sizeof *cv);
                            memmove(ct, ct + 1, (size_t)(nc - 1) * sizeof *ct);
                            nc--;
                        }
                        cv[nc] = v;
                        ct[nc++] = t;
                    }
                }
                for (q = 0; q < cur.nop; q++)
                    if (cur.op[q].v == v)
                        cur.op[q].v = t;
                if (rd) {
                    struct px_minsn *m = &ni[n++];
                    memset(m, 0, sizeof *m);
                    sprintf(m->text, "LDL%s \1%d, [R1+0x%lx]", wd64 ? ".64" : "", 0, slot[v]);
                    if (!slot[v])
                        sprintf(m->text, "LDL%s \1%d, [R1]", wd64 ? ".64" : "", 0);
                    m->op[0].v = t;
                    m->op[0].def = 1;
                    m->nop = 1;
                    m->guard = m->label = m->target = -1;
                    m->stmt = cur.stmt;
                }
                if (wr) {
                    struct px_minsn *m = &post[nafter++];
                    memset(m, 0, sizeof *m);
                    sprintf(m->text, "STL%s [R1+0x%lx], \1%d", wd64 ? ".64" : "", slot[v], 0);
                    if (!slot[v])
                        sprintf(m->text, "STL%s [R1], \1%d", wd64 ? ".64" : "", 0);
                    m->op[0].v = t;
                    m->nop = 1;
                    m->guard = m->label = m->target = -1;
                    m->stmt = cur.stmt;
                }
            }
            ni[n++] = cur;
            for (k = 0; k < nafter; k++)
                ni[n++] = post[k];
            if (cur.target >= 0)
                nc = 0;
        }
        n = ur_rewrite(&ni, n);
        free(o->i);
        o->i = ni;
        o->ni = n;
        /* (the new registers live for one instruction: they stay) */
        nospill = (unsigned char *)realloc(nospill, (size_t)o->nv + 1);
        for (i = nns; i < o->nv; i++)
            nospill[i] = (unsigned char)(i >= nv0);
        nns = o->nv;
    }
    free(b0);
    free(unif);
    free(cheap);
    ra_cheap = 0;
    ra_ncheap = 0;
    free(nospill);
    free(slot);
    free(vict);
    return 0;
}

/* (with the registers that keep what was loaded from the frame; where the machine has too few for those too,
   without them) */
/* PX_RACHECK: after the registers are given, follow which virtual register each machine register holds
   along every way through the function and report a read that finds another one there (a diagnosis: a read
   of what no way has written is reported too). */
static void ra_check(const struct px_mfunc *o)
{
    enum { NS = 264 };
    int ni = o->ni, nb = 0, i, k, b, ch, nbad = 0, pass;
    int *blk = (int *)malloc((size_t)(ni + 1) * sizeof(int)), *first, *last, *lab2blk, *st, cur[NS];
    for (i = 0; i < ni; i++) {
        if (i && (o->i[i].label >= 0 || ends_block(&o->i[i - 1])))
            nb++;
        blk[i] = nb;
    }
    nb++;
    first = (int *)malloc((size_t)(2 * nb + 2) * sizeof(int));
    last = first + nb + 1;
    lab2blk = (int *)malloc((size_t)(o->nlab + 1) * sizeof(int));
    st = (int *)malloc((size_t)nb * NS * sizeof(int));
    for (i = 0; i < o->nlab; i++)
        lab2blk[i] = -1;
    for (i = 0; i < ni; i++) {
        if (!i || blk[i] != blk[i - 1])
            first[blk[i]] = i;
        last[blk[i]] = i;
        if (o->i[i].label >= 0 && o->i[i].label < o->nlab)
            lab2blk[o->i[i].label] = blk[i];
    }
    for (i = 0; i < nb * NS; i++)
        st[i] = -2;
    for (k = 0; k < NS; k++)
        st[k] = -1;
    for (pass = 0; pass < 2; pass++) {
        do {
            ch = 0;
            for (b = 0; b < nb; b++) {
                int s2[2], x;
                const struct px_minsn *lm = &o->i[last[b]];
                if (st[b * NS] == -2 && b)
                    continue;
                memcpy(cur, st + b * NS, sizeof cur);
                for (i = first[b]; i <= last[b]; i++) {
                    const struct px_minsn *mi = &o->i[i];
                    for (k = 0; k < mi->nop; k++)
                        if (!mi->op[k].def || mi->op[k].def == 3) {
                            int v = mi->op[k].v, kd = o->vkind[v], p = o->phys[v], w = kd == PX_R_PRED ? 1 : mi->op[k].def == 3 ? 0 : width(kd), q;
                            if (p < 0)
                                continue;
                            if (kd == PX_R_PRED)
                                p += 256;
                            else if (mi->op[k].half)
                                p++, w = 1;
                            for (q = 0; q < w && p + q < NS; q++)
                                if (cur[p + q] != v && pass && nbad++ < 4000) {
                                    char bf[PX_MTEXT + 80];
                                    px_mprint(o, mi, bf);
                                    fprintf(stderr, "racheck: %d (statement %d): %s reads V%d in %s%d, which holds %d: %s\n", i, mi->stmt, mi->text[0] ? "it" : "?", v, kd == PX_R_PRED ? "P" : "R", kd == PX_R_PRED ? p - 256 : p + q, cur[p + q], bf);
                                }
                        }
                    if (mi->guard >= 0 && o->phys[mi->guard] >= 0 && cur[256 + o->phys[mi->guard]] != mi->guard && pass && nbad++ < 4000)
                        fprintf(stderr, "racheck: %d: the guard V%d in P%d, which holds %d\n", i, mi->guard, o->phys[mi->guard], cur[256 + o->phys[mi->guard]]);
                    for (k = 0; k < mi->nop; k++)
                        if (mi->op[k].def) {
                            int v = mi->op[k].v, kd = o->vkind[v], p = o->phys[v], w = kd == PX_R_PRED ? 1 : width(kd), q;
                            if (p < 0)
                                continue;
                            if (kd == PX_R_PRED)
                                p += 256;
                            for (q = 0; q < w && p + q < NS; q++)
                                cur[p + q] = v;
                        }
                }
                s2[0] = !((lm->target >= 0 && lm->guard < 0 && !lm->fall) || !strcmp(lm->text, "EXIT")) && b + 1 < nb ? b + 1 : -1;
                s2[1] = lm->target >= 0 && lm->target < o->nlab ? lab2blk[lm->target] : -1;
                for (x = 0; x < 2; x++)
                    if (s2[x] >= 0) {
                        int *t = st + s2[x] * NS;
                        if (t[0] == -2 && s2[x]) {
                            memcpy(t, cur, sizeof cur);
                            ch = 1;
                        } else
                            for (k = 0; k < NS; k++)
                                if (t[k] != cur[k] && t[k] != -1) {
                                    t[k] = -1;
                                    ch = 1;
                                }
                    }
            }
        } while (ch && !pass);
    }
    fprintf(stderr, "racheck: %d reads of a register that holds something else\n", nbad);
    free(blk);
    free(first);
    free(lab2blk);
    free(st);
}

static int px_ra1(struct px_mfunc *o, const char **err)
{
    int ncache = getenv("PX_LDCACHE") ? atoi(getenv("PX_LDCACHE")) : getenv("PX_RA0") ? 0 : 8, ni0 = o->ni, nv0 = o->nv;
    long frame0 = o->frame;
    struct px_minsn *i0;
    unsigned char *k0;
    if (ncache > 16)
        ncache = 16;
    if (ncache <= 0)
        return ra_run(o, err, 0);
    i0 = (struct px_minsn *)malloc(((size_t)ni0 + 1) * sizeof *i0);
    k0 = (unsigned char *)malloc((size_t)nv0 + 1);
    memcpy(i0, o->i, (size_t)ni0 * sizeof *i0);
    memcpy(k0, o->vkind, (size_t)nv0);
    if (ra_run(o, err, ncache)) {
        free(i0);
        free(k0);
        return 1;
    }
    free(o->i);
    free(o->phys);
    o->phys = 0;
    o->i = i0;
    o->ni = ni0;
    o->vkind = (unsigned char *)realloc(o->vkind, (size_t)nv0 + 1);
    memcpy(o->vkind, k0, (size_t)nv0);
    o->nv = nv0;
    o->frame = frame0;
    free(k0);
    return ra_run(o, err, 0);
}

/* A uniform register with more than one write (uniform's second kind: a quotient, a counter) costs a copy from
   the uniform register where it is read and one back where it is written, and nothing in the frame: it goes
   out of the machine's registers before others, as the ones written once do - while each that goes finds a
   uniform register. Where one of them would get a place in the frame instead (ufsm's forward kernels have
   all 55 uniform registers taken), the registers are given once more with those counted as any other.
   ufsm's fp4 wgrad kernel is 114.5 ms so for 123.8 (132 with uniform registers for what is written once
   alone; ptxas 60.3). PX_UMDCHEAP=1: always so, 0: never; PX_UMDLOG. */
/* A loop's back branch on a predicate the instruction just in front of it writes ("ISETP.LT.AND P0, PT, R12, 0x40,
   PT; @P0 BRA") waits the comparison's whole time: stall 15 and a yield, 20 cycles of an 8 by 8 FADD loop's 84 (lat's
   thr_fadd: 3.7 FADDs a cycle of an SM, ptxas's 5.9 with its comparison 20 places up). The comparison goes up past the
   instructions of its block that neither read nor write what it does, PX_BRH places (13); where what it compares is
   written just above (the counter's IADD), that goes up first. Only arithmetic of registers moves. PX_NOBRH */
static int bh_alu(const struct px_minsn *m)
{
    static const char *const ok[] = {"ISETP.", "IADD ", "IADD3 ", "LOP3.LUT ", "PLOP3.LUT ", "IMAD ", "SEL ", "VIMNMX", 0};
    int k;
    if (m->label >= 0 || m->target >= 0 || m->guard >= 0 || !m->text[0] || strchr(m->text, '['))
        return 0;
    for (k = 0; ok[k]; k++)
        if (!strncmp(m->text, ok[k], strlen(ok[k])))
            return 1;
    return 0;
}

static int bh_conf(const struct px_minsn *x, const struct px_minsn *y)
{
    int k, q;
    for (k = 0; k < x->nop; k++)
        for (q = 0; q < y->nop; q++)
            if (x->op[k].v == y->op[q].v && (x->op[k].def || y->op[q].def))
                return 1;
    for (k = 0; k < x->nop; k++)
        if (x->op[k].def && x->op[k].v == y->guard)
            return 1;
    return 0;
}

/* o->i[j] up by at most want places within its block; where it is now */
static int bh_up(struct px_mfunc *o, int j, int want)
{
    while (want > 0 && j > 0) {
        struct px_minsn t;
        const struct px_minsn *y = &o->i[j - 1];
        if (!y->text[0] || y->label >= 0 || ends_block(y) || !strncmp(y->text, "BSSY", 4) || !strncmp(y->text, "BSYNC", 5) ||
            !strncmp(y->text, "WARPSYNC", 8) || !strncmp(y->text, "BAR", 3) || bh_conf(&o->i[j], y))
            break;
        /* (nor in front of the copy of a uniform register its value comes from, nor of what a call returns) */
        if (!strncmp(y->text, "CALL", 4) || !strncmp(y->text, "R2UR", 4) || !strncmp(y->text, "LDCU", 4) || !strncmp(y->text, "S2R", 3) || !strncmp(y->text, "CS2R", 4))
            break;
        t = o->i[j], o->i[j] = o->i[j - 1], o->i[j - 1] = t;
        j--, want--;
    }
    return j;
}

static void ra_brhoist(struct px_mfunc *o)
{
    int i, want = getenv("PX_BRH") ? atoi(getenv("PX_BRH")) : 13, n = 0, *lab;
    if (getenv("PX_NOBRH") || want <= 0)
        return;
    lab = (int *)malloc(((size_t)o->nlab + 1) * sizeof(int));
    for (i = 0; i < o->nlab; i++)
        lab[i] = -1;
    for (i = 0; i < o->ni; i++)
        if (o->i[i].label >= 0 && o->i[i].label < o->nlab)
            lab[o->i[i].label] = i;
    for (i = 1; i < o->ni; i++) {
        const struct px_minsn *br = &o->i[i];
        int x = i - 1, k, w = 0, j, p;
        if (br->guard < 0 || br->target < 0 || br->target >= o->nlab || lab[br->target] < 0 || lab[br->target] > i || br->label >= 0)
            continue;
        if (!bh_alu(&o->i[x]))
            continue;
        for (k = 0; k < o->i[x].nop; k++)
            w |= o->i[x].op[k].def && o->i[x].op[k].v == br->guard;
        if (!w)
            continue;
        j = bh_up(o, x, want);
        /* (stopped by what writes what it compares: that first, then it again) */
        p = j - 1;
        if (j > 0 && i - j < want && bh_alu(&o->i[p]) && bh_conf(&o->i[j], &o->i[p])) {
            int q, ok = 1;
            for (q = 0; q < o->i[j].nop; q++) /* (only what it reads: not a register it writes) */
                if (o->i[j].op[q].def)
                    for (k = 0; k < o->i[p].nop; k++)
                        if (o->i[p].op[k].v == o->i[j].op[q].v)
                            ok = 0;
            if (ok && bh_up(o, p, want) < p)
                j = bh_up(o, j, want - (i - j));
        }
        n += j < x;
    }
    if (getenv("PX_URLOG") && n)
        fprintf(stderr, "brhoist: %d comparisons up\n", n);
    free(lab);
}

static int px_ra0(struct px_mfunc *o, const char **err);

/* ---- px_ra's answers kept for the function being compiled ----
 * px_compile's tries hand px_ra the same instructions more than once (13% of its calls on the megadv set): px_ra is a
 * function of the instructions, the registers' kinds, the packs, the frame, o->f, the arch's table and px_ra_maxreg,
 * px_ra_nomincta, px_ra_noregion and px_ra_s2r (the environment does not change), so what it made then is made again
 * from a copy. The input is kept whole as bytes and compared whole; px_ra_memo_reset at each px_compile. PX_NORAMEMO: not */
struct mm_buf {
    unsigned char *b;
    size_t n, cap;
};
static void mm_put(struct mm_buf *x, const void *p, size_t n)
{
    if (x->n + n > x->cap) {
        x->cap = (x->n + n) * 2 + 4096;
        x->b = (unsigned char *)realloc(x->b, x->cap);
    }
    memcpy(x->b + x->n, p, n);
    x->n += n;
}
static void mm_insns(struct mm_buf *x, const struct px_minsn *i, int ni)
{
    int q;
    for (q = 0; q < ni; q++) {
        const struct px_minsn *m = &i[q];
        mm_put(x, m->text, strlen(m->text) + 1);
        mm_put(x, &m->nop, sizeof m->nop);
        mm_put(x, &m->guard, sizeof m->guard);
        mm_put(x, &m->gneg, 1);
        mm_put(x, &m->label, sizeof m->label);
        mm_put(x, &m->target, sizeof m->target);
        mm_put(x, &m->fall, 1);
        mm_put(x, &m->stmt, sizeof m->stmt);
        mm_put(x, m->op, (size_t)m->nop * sizeof m->op[0]);
    }
}
static const unsigned char *mm_get(const unsigned char *p, void *d, size_t n)
{
    memcpy(d, p, n);
    return p + n;
}
static const unsigned char *mm_getinsns(const unsigned char *p, struct px_minsn *i, int ni)
{
    int q;
    for (q = 0; q < ni; q++) {
        struct px_minsn *m = &i[q];
        size_t l = strlen((const char *)p) + 1;
        memset(m, 0, sizeof *m);
        memcpy(m->text, p, l);
        p += l;
        p = mm_get(p, &m->nop, sizeof m->nop);
        p = mm_get(p, &m->guard, sizeof m->guard);
        p = mm_get(p, &m->gneg, 1);
        p = mm_get(p, &m->label, sizeof m->label);
        p = mm_get(p, &m->target, sizeof m->target);
        p = mm_get(p, &m->fall, 1);
        p = mm_get(p, &m->stmt, sizeof m->stmt);
        p = mm_get(p, m->op, (size_t)m->nop * sizeof m->op[0]);
    }
    return p;
}
struct mm_ent {
    unsigned long hash;
    struct mm_buf in, out;
    int r, errset;
    char *errtext;
};
static struct mm_ent mm_ent[16];
static int mm_n, mm_next;
static size_t mm_bytes;
void px_ra_memo_reset(void)
{
    int k;
    for (k = 0; k < mm_n; k++) {
        free(mm_ent[k].in.b), free(mm_ent[k].out.b), free(mm_ent[k].errtext);
        memset(&mm_ent[k], 0, sizeof mm_ent[k]);
    }
    mm_n = mm_next = 0;
    mm_bytes = 0;
}
static void mm_key(struct mm_buf *x, const struct px_mfunc *o)
{
    const void *f = o->f, *t = sass_classes;
    int g[5];
    g[0] = px_ra_maxreg, g[1] = px_ra_nomincta, g[2] = px_ra_noregion, g[3] = px_ra_s2r, g[4] = px_ra_nofull;
    mm_put(x, &f, sizeof f);
    mm_put(x, &t, sizeof t);
    mm_put(x, g, sizeof g);
    mm_put(x, &o->ni, sizeof o->ni);
    mm_put(x, &o->nv, sizeof o->nv);
    mm_put(x, &o->nlab, sizeof o->nlab);
    mm_put(x, &o->frame, sizeof o->frame);
    mm_put(x, &o->uses_desc, 1);
    mm_put(x, &o->nselur, 1);
    mm_put(x, o->selur, sizeof o->selur);
    mm_put(x, &o->npack, sizeof o->npack);
    if (o->npack > 0)
        mm_put(x, o->pack, (size_t)o->npack * sizeof o->pack[0]);
    mm_put(x, o->vkind, (size_t)o->nv);
    mm_insns(x, o->i, o->ni);
}
static unsigned long mm_hash(const struct mm_buf *x)
{
    unsigned long h = 1469598103u;
    size_t k;
    for (k = 0; k < x->n; k++)
        h = (h ^ x->b[k]) * 1099511628211u;
    return h;
}
int px_ra(struct px_mfunc *o, const char **err)
{
    /* (px_ra0 gets an error slot of its own, set to a mark: whether it wrote one is then known, and a copy of what it
       wrote is given where it is asked again - the text, in a buffer of this function's) */
    static const char mark[] = "";
    static char errcopy[512];
    struct mm_buf in, out;
    unsigned long h;
    const char *le = mark;
    int k, r, hasph;
    struct mm_ent *e;
    if (getenv("PX_NORAMEMO"))
        return px_ra0(o, err);
    memset(&in, 0, sizeof in);
    mm_key(&in, o);
    h = mm_hash(&in);
    for (k = 0; k < mm_n; k++) {
        e = &mm_ent[k];
        if (e->hash == h && e->in.n == in.n && !memcmp(e->in.b, in.b, in.n)) {
            const unsigned char *p = e->out.b;
            free(in.b);
            if (getenv("PX_RAMEMOCHECK")) {
                /* (PX_RAMEMOCHECK=1: made afresh as well and compared with what is kept - the instructions, kinds, nv, nlab,
                   frame, nregs, phys, the result and the error: abort where they differ) */
                struct mm_buf o2;
                const char *l2 = mark;
                int r2 = px_ra0(o, &l2), hp2 = o->phys != 0, same;
                memset(&o2, 0, sizeof o2);
                mm_put(&o2, &o->ni, sizeof o->ni);
                mm_put(&o2, &o->nv, sizeof o->nv);
                mm_put(&o2, &o->nlab, sizeof o->nlab);
                mm_put(&o2, &o->frame, sizeof o->frame);
                mm_put(&o2, &o->nregs, sizeof o->nregs);
                mm_insns(&o2, o->i, o->ni);
                mm_put(&o2, o->vkind, (size_t)o->nv);
                mm_put(&o2, &hp2, sizeof hp2);
                if (hp2)
                    mm_put(&o2, o->phys, (size_t)o->nv * sizeof(int));
                same = r2 == e->r && o2.n == e->out.n && !memcmp(o2.b, e->out.b, o2.n) && (l2 != mark) == e->errset &&
                       (l2 == mark || (!l2 && !e->errtext) || (l2 && e->errtext && !strcmp(l2, e->errtext)));
                free(o2.b);
                if (!same) {
                    fprintf(stderr, "px_ra memo: %s: the kept answer differs from a fresh one (result %d / %d, %lu / %lu bytes)\n",
                            o->f ? o->f->name : "?", e->r, r2, (unsigned long)e->out.n, (unsigned long)o2.n);
                    if (getenv("PX_RAMEMOCHECKLOG")) {
                        /* (where: the first instruction that differs, or the first register's place) */
                        int ni2, nv2, nl2, nr2, q2, hk;
                        long fr2;
                        const unsigned char *pk = e->out.b;
                        struct px_minsn *ki;
                        pk = mm_get(pk, &ni2, sizeof ni2), pk = mm_get(pk, &nv2, sizeof nv2), pk = mm_get(pk, &nl2, sizeof nl2);
                        pk = mm_get(pk, &fr2, sizeof fr2), pk = mm_get(pk, &nr2, sizeof nr2);
                        fprintf(stderr, "  kept ni %d nv %d nlab %d frame %ld nregs %d; fresh %d %d %d %ld %d\n", ni2, nv2, nl2, fr2, nr2, o->ni, o->nv, o->nlab, o->frame, o->nregs);
                        ki = (struct px_minsn *)malloc(((size_t)ni2 + 1) * sizeof *ki);
                        pk = mm_getinsns(pk, ki, ni2);
                        for (q2 = 0; q2 < ni2 && q2 < o->ni; q2++) {
                            struct mm_buf b1, b2;
                            memset(&b1, 0, sizeof b1), memset(&b2, 0, sizeof b2);
                            mm_insns(&b1, &ki[q2], 1), mm_insns(&b2, &o->i[q2], 1);
                            if (b1.n != b2.n || memcmp(b1.b, b2.b, b1.n)) {
                                fprintf(stderr, "  instruction %d: kept '%s' g%d l%d t%d s%d nop %d | fresh '%s' g%d l%d t%d s%d nop %d\n", q2, ki[q2].text, ki[q2].guard, ki[q2].label,
                                        ki[q2].target, ki[q2].stmt, ki[q2].nop, o->i[q2].text, o->i[q2].guard, o->i[q2].label, o->i[q2].target, o->i[q2].stmt, o->i[q2].nop);
                                free(b1.b), free(b2.b);
                                break;
                            }
                            free(b1.b), free(b2.b);
                        }
                        if (q2 == ni2 || q2 == o->ni) {
                            int *ph = 0;
                            unsigned char *vk = (unsigned char *)malloc((size_t)nv2 + 1);
                            pk = mm_get(pk, vk, (size_t)nv2);
                            pk = mm_get(pk, &hk, sizeof hk);
                            for (q2 = 0; q2 < nv2 && q2 < o->nv; q2++)
                                if (vk[q2] != o->vkind[q2]) {
                                    fprintf(stderr, "  vkind %d: %d | %d\n", q2, vk[q2], o->vkind[q2]);
                                    break;
                                }
                            if (hk) {
                                ph = (int *)malloc(((size_t)nv2 + 1) * sizeof(int));
                                mm_get(pk, ph, (size_t)nv2 * sizeof(int));
                                for (q2 = 0; q2 < nv2 && q2 < o->nv && o->phys; q2++)
                                    if (ph[q2] != o->phys[q2]) {
                                        fprintf(stderr, "  phys v%d: %d | %d (nv %d)\n", q2, ph[q2], o->phys[q2], nv2);
                                        break;
                                    }
                            }
                            free(ph), free(vk);
                        }
                        free(ki);
                    }
                    abort();
                }
                fprintf(stderr, "px_ra memo: %s: hit checked\n", o->f ? o->f->name : "?");
            }
            free(o->i);
            p = mm_get(p, &o->ni, sizeof o->ni);
            p = mm_get(p, &o->nv, sizeof o->nv);
            p = mm_get(p, &o->nlab, sizeof o->nlab);
            p = mm_get(p, &o->frame, sizeof o->frame);
            p = mm_get(p, &o->nregs, sizeof o->nregs);
            o->i = (struct px_minsn *)malloc(((size_t)o->ni + 1) * sizeof *o->i);
            p = mm_getinsns(p, o->i, o->ni);
            o->vkind = (unsigned char *)realloc(o->vkind, (size_t)o->nv + 1);
            p = mm_get(p, o->vkind, (size_t)o->nv);
            p = mm_get(p, &hasph, sizeof hasph);
            free(o->phys);
            o->phys = 0;
            if (hasph) {
                o->phys = (int *)malloc(((size_t)o->nv + 1) * sizeof(int));
                mm_get(p, o->phys, (size_t)o->nv * sizeof(int));
            }
            if (e->errset) {
                if (e->errtext) {
                    strcpy(errcopy, e->errtext);
                    *err = errcopy;
                } else
                    *err = 0;
            }
            return e->r;
        }
    }
    r = px_ra0(o, &le);
    if (le != mark)
        *err = le;
    hasph = o->phys != 0;
    memset(&out, 0, sizeof out);
    mm_put(&out, &o->ni, sizeof o->ni);
    mm_put(&out, &o->nv, sizeof o->nv);
    mm_put(&out, &o->nlab, sizeof o->nlab);
    mm_put(&out, &o->frame, sizeof o->frame);
    mm_put(&out, &o->nregs, sizeof o->nregs);
    mm_insns(&out, o->i, o->ni);
    mm_put(&out, o->vkind, (size_t)o->nv);
    mm_put(&out, &hasph, sizeof hasph);
    if (hasph)
        mm_put(&out, o->phys, (size_t)o->nv * sizeof(int)); /* (phys[nv] is never written) */
    /* (not kept where the error is longer than the copy's buffer, or past 64 MB for the function) */
    if ((le != mark && le && strlen(le) >= sizeof errcopy) || mm_bytes + in.n + out.n > ((size_t)64 << 20)) {
        free(in.b), free(out.b);
        return r;
    }
    if (mm_n < 16)
        e = &mm_ent[mm_n++];
    else {
        e = &mm_ent[mm_next];
        mm_next = (mm_next + 1) % 16;
        mm_bytes -= e->in.n + e->out.n;
        free(e->in.b), free(e->out.b), free(e->errtext);
    }
    memset(e, 0, sizeof *e);
    e->hash = h;
    e->in = in;
    e->out = out;
    e->r = r;
    e->errset = le != mark;
    if (e->errset && le) {
        e->errtext = (char *)malloc(strlen(le) + 1);
        strcpy(e->errtext, le);
    }
    mm_bytes += in.n + out.n;
    return r;
}

static int px_ra0(struct px_mfunc *o, const char **err)
{
    int ni0 = o->ni, nv0 = o->nv, r;
    long frame0 = o->frame;
    struct px_minsn *i0;
    unsigned char *k0;
    const char *e = getenv("PX_UMDCHEAP");
    ra_brhoist(o);
    if (getenv("PX_DUMPVIR")) { /* (the instructions as px_ra gets them, with the packs) */
        static int once;
        int q, k2;
        char b[PX_MTEXT + 80];
        if (!once++) {
            for (q = 0; q < o->npack; q++) {
                fprintf(stderr, "vir: pack %d: V%d =", q, o->pack[q].g);
                for (k2 = 0; k2 < o->pack[q].n; k2++)
                    fprintf(stderr, " V%d", o->pack[q].v[k2]);
                fprintf(stderr, "\n");
            }
            for (q = 0; q < o->ni; q++) {
                px_mprint(o, &o->i[q], b);
                fprintf(stderr, "vir: %d: %s%s\n", q, o->i[q].label >= 0 ? "(label) " : "", b);
            }
        }
    }
    if (e || getenv("PX_NOUMD") || getenv("PX_NOUR")) {
        ra_umdcheap = e && atoi(e) > 0 ? 2 : 0; /* (2: and no giving up) */
        r = px_ra1(o, err);
        ra_umdcheap = 0;
        return r;
    }
    i0 = (struct px_minsn *)malloc(((size_t)ni0 + 1) * sizeof *i0);
    k0 = (unsigned char *)malloc((size_t)nv0 + 1);
    memcpy(i0, o->i, (size_t)ni0 * sizeof *i0);
    memcpy(k0, o->vkind, (size_t)nv0);
    ra_umdcheap = 1;
    r = px_ra1(o, err);
    ra_umdcheap = 0;
    if (getenv("PX_UMDLOG"))
        fprintf(stderr, "umd: %s: %s\n", o->f ? o->f->name : "?", r ? "what is written more than once goes first" : ra_umdframe ? "one of them to the frame: once more without" : "no registers so: once more without");
    if (r) {
        free(i0);
        free(k0);
        return r;
    }
    free(o->i);
    free(o->phys);
    o->phys = 0;
    o->i = i0;
    o->ni = ni0;
    o->vkind = (unsigned char *)realloc(o->vkind, (size_t)nv0 + 1);
    memcpy(o->vkind, k0, (size_t)nv0);
    o->nv = nv0;
    o->frame = frame0;
    free(k0);
    return px_ra1(o, err);
}

/* (a decimal int at b, as sprintf's "%d": this runs for every instruction many times over - sprintf was a tenth of own
   SASS's time) */
static int put_dec(char *b, int v)
{
    char t[12];
    int n = 0, k = 0;
    unsigned u = v < 0 ? 0u - (unsigned)v : (unsigned)v;
    if (v < 0)
        b[n++] = '-';
    do
        t[k++] = (char)('0' + u % 10);
    while ((u /= 10) != 0);
    while (k > 0)
        b[n++] = t[--k];
    return n;
}

/* An instruction as text with the machine's registers; a branch's target as ".L<n>". */
int px_mprint_phys(const struct px_mfunc *o, const struct px_minsn *mi, char *b)
{
    int n = 0;
    const char *p;
    if (mi->guard >= 0) {
        b[n++] = '@';
        if (mi->gneg)
            b[n++] = '!';
        b[n++] = 'P';
        n += put_dec(b + n, o->phys[mi->guard]);
        b[n++] = ' ';
    }
    for (p = mi->text; *p; p++) {
        if (*p == '\1') {
            const struct px_mop *q = &mi->op[p[1] - '0'];
            p++;
            if (o->vkind[q->v] == PX_R_PRED) {
                b[n++] = 'P';
                n += put_dec(b + n, o->phys[q->v]);
            } else {
                b[n++] = 'R';
                n += put_dec(b + n, o->phys[q->v] + q->half);
            }
        } else
            b[n++] = *p;
    }
    if (mi->target >= 0) {
        memcpy(b + n, " .L", 3);
        n += 3;
        n += put_dec(b + n, mi->target);
    }
    b[n] = 0;
    return n;
}

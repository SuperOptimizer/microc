/* x86-64 kernels for comparing mcc's code with gcc's and clang's (bench/x64/cmp.sh): the shapes found slow in ultra
   (/home/forrest/ultra, the customer whose host code this compiler builds) and the usual suspects beside them. Each
   kernel is out of line, run REPS times, and the least time per element of five runs is printed with a checksum
   that must be the same for every compiler:  name ns-per-element checksum
   Add a kernel with K(name, elements per call, call). */
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define NI __attribute__((noinline))
enum { N = 4096 };
static float fa[N + 64], fb[N + 64], fc[N + 64];
static double da[N + 64], db[N + 64];
static int32_t ia[N + 64], ib[N + 64];
static uint8_t ba[N + 64], bb[N + 64], bc[N + 64];
static uint16_t ha[N + 64], hb[N + 64];
static int64_t qa[N + 64];
static double chk;

/* ---- vectors that do not fit the registers (ultra opt.c core, ref.c conv) ---- */
typedef float v8 __attribute__((vector_size(32)));
typedef float v16 __attribute__((vector_size(64)));
static inline v8 ld8(const float *p) { v8 v; memcpy(&v, p, 32); return v; }
static inline void st8(float *p, v8 v) { memcpy(p, &v, 32); }
#define AC(r) v8 c##r##0 = z, c##r##1 = z;
#define FM(r) s = a[r]; c##r##0 += s * b0; c##r##1 += s * b1;
#define SV(r) st8(t + 16 * r, c##r##0); st8(t + 16 * r + 8, c##r##1);
NI static void tile(const float *a, const float *b, int nk, float *t)
{
    const v8 z = ld8(b) * 0.f;
    AC(0) AC(1) AC(2) AC(3) AC(4) AC(5) AC(6) AC(7)
    for (int k = 0; k < nk; k++, a += 8, b += 16) {
        const v8 b0 = ld8(b), b1 = ld8(b + 8); float s;
        FM(0) FM(1) FM(2) FM(3) FM(4) FM(5) FM(6) FM(7)
    }
    SV(0) SV(1) SV(2) SV(3) SV(4) SV(5) SV(6) SV(7)
}
#define K8(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7)
NI static void conv(const float *const *p, const float *wt, int ci, int co, float *y)
{
    const v16 zv = {0};
#define INI(k) v16 a##k = zv, e##k = zv; const float *p##k = p[k];
    K8(INI)
    for (int i = 0; i < ci; i++, wt += co) {
        const v16 w0 = *(const v16 *)wt, w1 = *(const v16 *)(wt + 16);
#define PL(k) const float s##k = p##k[i];
#define FMA(k) a##k += w0 * s##k; e##k += w1 * s##k;
        K8(PL)
        K8(FMA)
    }
#define STO(k) *(v16 *)(y + 32 * k) = a##k; *(v16 *)(y + 32 * k + 16) = e##k;
    K8(STO)
}

/* ---- always_inline kernels in a loop that counts to a constant (volcomp.h vf_dct16_inv_avx2) ---- */
#define AI __attribute__((always_inline)) static inline
AI void bfly(float *in, float *out)
{
    for (int k = 0; k < 8; k++) out[k] = in[k] + in[15 - k], out[15 - k] = (in[k] - in[15 - k]) * 0.5f;
}
AI void line(float *p, ptrdiff_t es)
{
    float in[16], out[16];
    for (int t = 0; t < 16; t++) in[t] = p[t * es];
    bfly(in, out); bfly(out, in); bfly(in, out);
    for (int t = 0; t < 16; t++) p[t * es] = out[t];
}
NI static void planes(float *blk, unsigned zmask)
{
    for (int z = 0; z < 16; z++) {
        if (!(zmask >> z & 1u)) continue;
        line(blk + z * 256, 1); line(blk + z * 256 + 128, 1); line(blk + z * 256, 16); line(blk + z * 256 + 8, 16);
    }
}

/* ---- a choice on a value the loop does not change (ultra emul2.c box) ---- */
NI static void box(const float *a, float *b, int m, int r, int mx)
{
    for (int i = 0; i < m; i++) {
        float o = 0;
        for (int d = -r; d <= r; d++) {
            const int e = i + d < 0 ? 0 : i + d >= m ? m - 1 : i + d;
            o = mx ? fmaxf(o, a[e]) : o + a[e];
        }
        b[i] = o;
    }
}

/* ---- a distance transform's inner loop (ultra data.c edt_yz): as written, and as an 8-bit running minimum ---- */
NI static void edt_cond(uint8_t *o, const uint8_t *q, int64_t n, int64_t k)
{
    for (int64_t x = 0; x < n; x++) { const int64_t v = q[x] + k * k; if (v < o[x]) o[x] = (uint8_t)v; }
}
NI static void edt_min8(uint8_t *o, const uint8_t *q, int64_t n, int64_t k)
{
    const unsigned kk = k * k > 255 ? 255u : (unsigned)(k * k);
    for (int64_t x = 0; x < n; x++) { const unsigned s = q[x] + kk, v = s > 255 ? 255 : s; o[x] = (uint8_t)(v < o[x] ? v : o[x]); }
}

/* ---- the usual suspects ---- */
NI static void saxpy(float *y, const float *x, float a, int n) { for (int i = 0; i < n; i++) y[i] += a * x[i]; }
NI static int64_t sum_u8(const uint8_t *p, int n) { int64_t s = 0; for (int i = 0; i < n; i++) s += p[i]; return s; }
NI static int32_t dot_i16(const uint16_t *a, const uint16_t *b, int n) { int32_t s = 0; for (int i = 0; i < n; i++) s += (int16_t)a[i] * (int16_t)b[i]; return s; }
NI static void relu(float *y, const float *x, int n) { for (int i = 0; i < n; i++) y[i] = x[i] > 0 ? x[i] : 0; }
NI static void u8_to_f(float *y, const uint8_t *x, float sc, float of, int n) { for (int i = 0; i < n; i++) y[i] = (float)x[i] * sc + of; }
NI static void f_to_u8(uint8_t *y, const float *x, int n) { for (int i = 0; i < n; i++) { const float v = x[i] * 16.f + 128.f; y[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); } }
NI static uint32_t amax_bits(const float *v, int n)
{
    uint32_t a = 0;
    for (int i = 0; i < n; i++) { uint32_t u; memcpy(&u, v + i, 4); u &= 0x7fffffffu; a = u > a ? u : a; }
    return a;
}
NI static void hist(uint32_t *h, const uint8_t *p, int n) { for (int i = 0; i < n; i++) h[p[i]]++; }
NI static int64_t idx_int(const int32_t *a, int n, int stride) { int64_t s = 0; for (int i = 0; i < n; i++) s += a[i * stride & (N - 1)]; return s; }
NI static uint32_t div_const(const int32_t *a, int n) { uint32_t s = 0; for (int i = 0; i < n; i++) s += (uint32_t)a[i] / 7u + (uint32_t)(a[i] % 10); return s; }
NI static int popc(const int64_t *a, int n) { int s = 0; for (int i = 0; i < n; i++) s += __builtin_popcountll((uint64_t)a[i]); return s; }
NI static void sat_add(uint8_t *y, const uint8_t *a, const uint8_t *b, int n) { for (int i = 0; i < n; i++) { const unsigned s = a[i] + b[i]; y[i] = (uint8_t)(s > 255 ? 255 : s); } }
NI static double dsum_sq(const double *a, const double *b, int n) { double s = 0; for (int i = 0; i < n; i++) { const double d = a[i] - b[i]; s += d * d; } return s; }
NI static void blur3(float *y, const float *x, int n) { for (int i = 1; i < n - 1; i++) y[i] = 0.25f * x[i - 1] + 0.5f * x[i] + 0.25f * x[i + 1]; }
NI static int count_gt(const float *x, float t, int n) { int c = 0; for (int i = 0; i < n; i++) c += x[i] > t; return c; }
struct rec { int32_t a; float w; uint8_t k; };
static struct rec recs[N];
NI static double recsum(const struct rec *r, int n) { double s = 0; for (int i = 0; i < n; i++) if (r[i].k & 1) s += r[i].a * (double)r[i].w; return s; }
NI static void copy_small(uint8_t *d, const uint8_t *s, int n) { for (int i = 0; i + 24 <= n; i += 24) memcpy(d + i, s + i, 24); }
NI static uint32_t hashmix(const int32_t *a, int n) { uint32_t h = 1; for (int i = 0; i < n; i++) { h ^= (uint32_t)a[i] * 0x9e3779b1u; h ^= h >> 15; h *= 0x85ebca77u; } return h; }

/* (so that no call is worked out once for all the repetitions: memory may have changed) */
#define HIDE(p) __asm__ volatile("" : : "r"(p) : "memory")
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + 1e-9 * (double)t.tv_nsec; }
#define K(name, elems, reps, call) \
    do { \
        double best = 1e30; \
        for (int run = 0; run < 5; run++) { \
            const double t0 = now(); \
            for (int rep = 0; rep < (reps); rep++) { HIDE(&chk); call; } \
            const double d = now() - t0; \
            if (d < best) best = d; \
        } \
        printf("%-10s %8.3f %.9g\n", name, best / (reps) / (elems) * 1e9, chk); \
        chk = 0; \
    } while (0)

int main(void)
{
    static float t[128], y[256], blk[4096], bo[N];
    static uint32_t h[256];
    static float cu[8][64], cw[64 * 32] __attribute__((aligned(64))), cy[256] __attribute__((aligned(64)));
    const float *cp[8];
    for (int i = 0; i < N + 64; i++) {
        fa[i] = (float)(i * 7 % 13 - 6) * 0.25f; fb[i] = (float)(i * 5 % 11 - 5) * 0.5f; da[i] = i * 3 % 17 - 8; db[i] = i * 11 % 19 - 9;
        ia[i] = (int32_t)((uint32_t)i * 2654435u % 100003u) - 50000; ib[i] = i * 31 % 257; ba[i] = (uint8_t)(i * 37 % 251); bb[i] = (uint8_t)(i * 101 % 239);
        ha[i] = (uint16_t)(i * 73 % 4099); hb[i] = (uint16_t)(i * 29 % 2053); qa[i] = (int64_t)i * 0x9e3779b97f4a7c15ll;
    }
    for (int i = 0; i < N; i++) recs[i].a = ia[i], recs[i].w = fa[i], recs[i].k = ba[i];
    for (int k = 0; k < 8; k++) { cp[k] = cu[k]; for (int i = 0; i < 64; i++) cu[k][i] = (float)((i * 7 + k) % 13 - 6); }
    for (int i = 0; i < 64 * 32; i++) cw[i] = (float)(i * 5 % 11 - 5);
    for (int i = 0; i < 4096; i++) blk[i] = (float)(i * 7 % 13 - 6);
    (void)y;
    K("tile", 256, 20000, (tile(fa, fb, 256, t), chk += t[5] + t[127]));
    K("conv", 64, 20000, (conv(cp, cw, 64, 32, cy), chk += cy[3] + cy[255]));
    K("planes", 4096, 2000, (planes(blk, 0xffffu), chk += blk[77], blk[77] = 1));
    K("box_sum", N, 500, (box(fa, bo, N, 2, 0), chk += bo[9]));
    K("box_max", N, 500, (box(fa, bo, N, 2, 1), chk += bo[9]));
    K("edt_cond", N, 2000, (memset(bc, 200, N), edt_cond(bc, ba, N, rep % 9 - 4), chk += bc[rep % N]));
    K("edt_min8", N, 2000, (memset(bc, 200, N), edt_min8(bc, ba, N, rep % 9 - 4), chk += bc[rep % N]));
    K("saxpy", N, 5000, (saxpy(fc, fa, 0.5f, N), chk += fc[rep % N], fc[rep % N] = 0));
    K("sum_u8", N, 5000, chk += (double)sum_u8(ba, N));
    K("dot_i16", N, 5000, chk += dot_i16(ha, hb, N));
    K("relu", N, 5000, (relu(fc, fa, N), chk += fc[rep % N]));
    K("u8_to_f", N, 5000, (u8_to_f(fc, ba, 0.5f, 1.f, N), chk += fc[rep % N]));
    K("f_to_u8", N, 5000, (f_to_u8(bc, fa, N), chk += bc[rep % N]));
    K("amax", N, 5000, chk += amax_bits(fa, N));
    K("hist", N, 5000, (hist(h, ba, N), chk += h[rep & 255]));
    K("idx_int", N, 5000, chk += (double)idx_int(ia, N, 3));
    K("div_const", N, 5000, chk += div_const(ia, N));
    K("popcount", N, 5000, chk += popc(qa, N));
    K("sat_add", N, 5000, (sat_add(bc, ba, bb, N), chk += bc[rep % N]));
    K("dsum_sq", N, 5000, chk += dsum_sq(da, db, N));
    K("blur3", N, 5000, (blur3(fc, fa, N), chk += fc[1 + rep % (N - 2)]));
    K("count_gt", N, 5000, chk += count_gt(fa, 0.3f, N));
    K("recsum", N, 5000, chk += recsum(recs, N));
    K("copy24", N, 5000, (copy_small(bc, ba, N), chk += bc[rep % N]));
    K("hashmix", N, 5000, chk += hashmix(ia, N));
    return 0;
}

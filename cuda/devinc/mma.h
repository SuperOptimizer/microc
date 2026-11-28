/* mcc CUDA: nvcuda::wmma for 16x16x16 tiles.
   Halves multiplied into float sums go through the tensor cores: a tile is two mma.sync.aligned.m16n8k16 (the
   columns 0-7 and 8-15), which is what the GPU's assembler makes of wmma.mma itself, so the sums are the ones
   NVIDIA's compiler gets. Until 2026-11-28 the header had no instruction of its own and every product was 16 fma in
   a thread: ufsm's Muon step with --muon-tc 1 took 479 ms where nvcc's took 185 (RTX PRO 4000). The sums differ from
   those in their last bits (the tensor core adds its 16 products in another order).
   The fragments are laid out as mma.sync has them. With g = lane / 4 and t = lane % 4, a thread owns of
     the accumulator (16 x 16), x[e]:  row g + 8 (e / 2 % 2), column 2 t + e % 2 + 8 (e / 4)
     A (16 x 16), halves e = 0 .. 7:   row g + 8 (e / 2 % 2), column 2 t + e % 2 + 8 (e / 4)
     B (16 x 16), halves e = 0 .. 7:   row 2 t + e % 2 + 8 (e / 2 % 2), column g + 8 (e / 4)
   A and B keep their halves packed two to a register (r[]), and remember where the matrix lies besides (p, ldm):
   other element types than half, or other sums than float, are multiplied from there in plain arithmetic, so for
   those the matrices must stay as they were loaded until the multiplication.
   -D__MCC_WMMA_SOFT (mcc: MCC_WMMASOFT=1 in the environment): plain arithmetic for halves too, the sums as before. */
#ifndef MCUDA_MMA_H
#define MCUDA_MMA_H
#include <cuda_fp16.h>
namespace nvcuda {
namespace wmma {
struct matrix_a { char u; };
struct matrix_b { char u; };
struct accumulator { char u; };
struct row_major { char u; };
struct col_major { char u; };
enum layout_t { mem_row_major, mem_col_major };
template <class Use, int m, int n, int k, class T, class Layout = void> struct fragment {
    static constexpr int num_elements = 8;
    static constexpr bool row = !__is_same(Layout, col_major);
    static constexpr int use = __is_same(Use, matrix_a) ? 1 : __is_same(Use, matrix_b) ? 2 : 0;
#ifdef __MCC_WMMA_SOFT
    static constexpr bool hw = false;
#else
    static constexpr bool hw = __is_same(T, __half);
#endif
    static constexpr bool f32 = __is_same(T, float);
    T x[8];
    const T *p;
    unsigned ldm;
    unsigned r[4];
};
__device__ static __forceinline__ unsigned __wmma_lane(void) { return (threadIdx.x + blockDim.x * (threadIdx.y + blockDim.y * threadIdx.z)) & 31u; }
/* the accumulator's (and A's) element e of this thread: its row and column */
__device__ static __forceinline__ unsigned __wmma_row(unsigned l, int e) { return (l >> 2) + ((e >> 1 & 1) << 3); }
__device__ static __forceinline__ unsigned __wmma_col(unsigned l, int e) { return ((l & 3) << 1) + (e & 1) + ((e >> 2) << 3); }
template <class F, class V> __device__ static __forceinline__ void fill_fragment(F &f, V v) { for (int i = 0; i < 8; i++) f.x[i] = v; }
/* A or B: where it lies, and (halves) this thread's eight of them */
template <class F, class T> __device__ static __forceinline__ void load_matrix_sync(F &f, const T *p, unsigned ldm) {
    f.p = p; f.ldm = ldm;
    if (F::hw && F::use) {
        const unsigned l = __wmma_lane();
        unsigned short h[8];
        for (int e = 0; e < 8; e++) {
            /* A: (row, column) as the accumulator's; B: the same two numbers the other way round */
            const unsigned u = __wmma_row(l, e), w = __wmma_col(l, e);
            const unsigned i = F::use == 1 ? u : ((l & 3) << 1) + (e & 1) + ((e >> 1 & 1) << 3), j = F::use == 1 ? w : (l >> 2) + ((e >> 2) << 3);
            h[e] = __half_as_ushort((__half)(F::row ? p[i * ldm + j] : p[j * ldm + i]));
        }
        for (int q = 0; q < 4; q++) f.r[q] = (unsigned)h[2 * q] | (unsigned)h[2 * q + 1] << 16;
    }
}
template <class F, class T> __device__ static __forceinline__ void load_matrix_sync(F &f, const T *p, unsigned ldm, layout_t layout) {
    const unsigned l = __wmma_lane();
    for (int e = 0; e < 8; e++) { const unsigned i = __wmma_row(l, e), j = __wmma_col(l, e); f.x[e] = layout == mem_row_major ? p[i * ldm + j] : p[j * ldm + i]; }
}
template <class T, class F> __device__ static __forceinline__ void store_matrix_sync(T *p, const F &f, unsigned ldm, layout_t layout) {
    const unsigned l = __wmma_lane();
    for (int e = 0; e < 8; e++) { const unsigned i = __wmma_row(l, e), j = __wmma_col(l, e); if (layout == mem_row_major) p[i * ldm + j] = f.x[e]; else p[j * ldm + i] = f.x[e]; }
}
template <class D, class A, class B> __device__ static __forceinline__ void mma_sync(D &d, const A &a, const B &b, const D &c) {
    if (A::hw && B::hw && D::f32) {
        float s0 = (float)c.x[0], s1 = (float)c.x[1], s2 = (float)c.x[2], s3 = (float)c.x[3], s4 = (float)c.x[4], s5 = (float)c.x[5], s6 = (float)c.x[6], s7 = (float)c.x[7];
        asm volatile("mma.sync.aligned.m16n8k16.row.col.f32.f16.f16.f32 {%0,%1,%2,%3}, {%4,%5,%6,%7}, {%8,%9}, {%0,%1,%2,%3};\n"
                     : "+f"(s0), "+f"(s1), "+f"(s2), "+f"(s3) : "r"(a.r[0]), "r"(a.r[1]), "r"(a.r[2]), "r"(a.r[3]), "r"(b.r[0]), "r"(b.r[1]));
        asm volatile("mma.sync.aligned.m16n8k16.row.col.f32.f16.f16.f32 {%0,%1,%2,%3}, {%4,%5,%6,%7}, {%8,%9}, {%0,%1,%2,%3};\n"
                     : "+f"(s4), "+f"(s5), "+f"(s6), "+f"(s7) : "r"(a.r[0]), "r"(a.r[1]), "r"(a.r[2]), "r"(a.r[3]), "r"(b.r[2]), "r"(b.r[3]));
        d.x[0] = s0; d.x[1] = s1; d.x[2] = s2; d.x[3] = s3; d.x[4] = s4; d.x[5] = s5; d.x[6] = s6; d.x[7] = s7;
        return;
    }
    const unsigned l = __wmma_lane();
    for (int e = 0; e < 8; e++) {
        const unsigned i = __wmma_row(l, e), j = __wmma_col(l, e);
        float s = (float)c.x[e];
        for (unsigned k = 0; k < 16; k++) {
            const float av = (float)(A::row ? a.p[i * a.ldm + k] : a.p[k * a.ldm + i]);
            const float bv = (float)(B::row ? b.p[k * b.ldm + j] : b.p[j * b.ldm + k]);
            s += av * bv;
        }
        d.x[e] = s;
    }
}
}
}
#endif

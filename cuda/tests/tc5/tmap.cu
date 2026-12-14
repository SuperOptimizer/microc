/* cuda/tests/tc5/tmap.cu (cuda/tests/tc5.sh): TMA (cp.async.bulk.tensor, sm_90 on) box loads and stores against a reference of
   their layout: a 3-D bf16-sized tensor with padded rows, boxes partly outside it (zeros there), swizzle none / 32 / 64 /
   128 bytes, the mbarrier's transaction bytes expected before (arrive.expect_tx) and after (expect_tx after the copy is
   issued) the copy; the store writes the box back to a second tensor, the part inside it only. A 1-D cp.async.bulk too.
   Prints "ok" or what differs. */
#include <cuda.h>
#include <cuda_runtime.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define D0 40
#define D1 7
#define D2 3
#define P0 48 /* the row's elements in memory (a multiple of 8: 16 bytes) */
#define BOX1 4
#define BOX2 2

__device__ static unsigned sm_addr(const void *p) { return (unsigned)__cvta_generic_to_shared(p); }

__global__ void k_tmap(const CUtensorMap *tm, const CUtensorMap *ts, unsigned char *out, int c0, int c1, int c2, int bytes, int late,
                       int s0, int s1, int s2)
{
    extern __shared__ __align__(1024) unsigned char sm[];
    __shared__ __align__(8) unsigned long long bar;
    unsigned s = sm_addr(sm), mb = sm_addr(&bar), done = 0;
    int i;
    if (threadIdx.x == 0) {
        asm volatile("mbarrier.init.shared::cta.b64 [%0], 1;" ::"r"(mb));
        asm volatile("fence.proxy.async.shared::cta;");
        if (!late)
            asm volatile("mbarrier.arrive.expect_tx.shared::cta.b64 _, [%0], %1;" ::"r"(mb), "r"(bytes));
        asm volatile("cp.async.bulk.tensor.3d.shared::cluster.global.tile.mbarrier::complete_tx::bytes [%0], [%1, {%2, %3, %4}], [%5];"
                     ::"r"(s), "l"(tm), "r"(c0), "r"(c1), "r"(c2), "r"(mb) : "memory");
        if (late) {
            asm volatile("mbarrier.expect_tx.shared::cta.b64 [%0], %1;" ::"r"(mb), "r"(bytes));
            asm volatile("mbarrier.arrive.shared::cta.b64 _, [%0];" ::"r"(mb));
        }
    }
    __syncthreads();
    while (!done)
        asm volatile("{\n .reg .pred P;\n mbarrier.try_wait.parity.shared::cta.b64 P, [%1], 0;\n selp.u32 %0, 1, 0, P;\n}" : "=r"(done) : "r"(mb));
    for (i = threadIdx.x; i < bytes; i += blockDim.x)
        out[i] = sm[i];
    __syncthreads();
    if (threadIdx.x == 0) {
        asm volatile("fence.proxy.async.shared::cta;");
        asm volatile("cp.async.bulk.tensor.3d.global.shared::cta.tile.bulk_group [%0, {%1, %2, %3}], [%4];"
                     ::"l"(ts), "r"(s0), "r"(s1), "r"(s2), "r"(s) : "memory");
        asm volatile("cp.async.bulk.commit_group;");
        asm volatile("cp.async.bulk.wait_group 0;");
    }
}

/* a 1-D bulk copy in and out */
__global__ void k_bulk(const unsigned char *in, unsigned char *out, int bytes)
{
    extern __shared__ __align__(1024) unsigned char sm[];
    __shared__ __align__(8) unsigned long long bar;
    unsigned s = sm_addr(sm), mb = sm_addr(&bar), done = 0;
    if (threadIdx.x == 0) {
        asm volatile("mbarrier.init.shared::cta.b64 [%0], 1;" ::"r"(mb));
        asm volatile("fence.proxy.async.shared::cta;");
        asm volatile("mbarrier.arrive.expect_tx.shared::cta.b64 _, [%0], %1;" ::"r"(mb), "r"(bytes));
        asm volatile("cp.async.bulk.shared::cluster.global.mbarrier::complete_tx::bytes [%0], [%1], %2, [%3];"
                     ::"r"(s), "l"(in), "r"(bytes), "r"(mb) : "memory");
    }
    while (!done)
        asm volatile("{\n .reg .pred P;\n mbarrier.try_wait.parity.shared::cta.b64 P, [%1], 0;\n selp.u32 %0, 1, 0, P;\n}" : "=r"(done) : "r"(mb));
    __syncthreads();
    if (threadIdx.x == 0) {
        asm volatile("fence.proxy.async.shared::cta;");
        asm volatile("cp.async.bulk.global.shared::cta.bulk_group [%0], [%1], %2;" ::"l"(out), "r"(s), "r"(bytes) : "memory");
        asm volatile("cp.async.bulk.commit_group;");
        asm volatile("cp.async.bulk.wait_group 0;");
    }
}

typedef CUresult (*enc_t)(CUtensorMap *, CUtensorMapDataType, unsigned, void *, const unsigned long long *, const unsigned long long *,
                          const unsigned *, const unsigned *, CUtensorMapInterleave, CUtensorMapSwizzle, CUtensorMapL2promotion,
                          CUtensorMapFloatOOBfill);

static uint16_t host[D2 * D1 * P0], back[D2 * D1 * P0], want_back[D2 * D1 * P0];

int main(void)
{
    enc_t enc = 0;
    cudaDriverEntryPointQueryResult qr;
    uint16_t *dg, *ds;
    unsigned char *dout, got[8192], want[8192], *dbi, *dbo;
    CUtensorMap *dtm;
    int bad = 0, sw, late, i, j, k, t, st[3];
    static const int cs[][3] = {{0, 0, 0}, {24, -1, 2}, {-8, 5, -1}};
    if (cudaGetDriverEntryPointByVersion("cuTensorMapEncodeTiled", (void **)&enc, 12000, cudaEnableDefault, &qr) || !enc) {
        printf("no cuTensorMapEncodeTiled\n");
        return 1;
    }
    for (i = 0; i < D2 * D1 * P0; i++)
        host[i] = (uint16_t)(i * 7 + 1);
    cudaMalloc((void **)&dg, sizeof host);
    cudaMalloc((void **)&ds, sizeof host);
    cudaMalloc((void **)&dout, 8192);
    cudaMalloc((void **)&dtm, 2 * sizeof(CUtensorMap));
    cudaMemcpy(dg, host, sizeof host, cudaMemcpyHostToDevice);
    cudaFuncSetAttribute(k_tmap, cudaFuncAttributeMaxDynamicSharedMemorySize, 8192);
    for (sw = 0; sw < 4; sw++)
        for (t = 0; t < 3; t++)
            for (late = 0; late < 2; late++) {
                /* the box's innermost edge: the swizzle's span (16 elements without one) */
                unsigned box0 = sw ? (16u << sw) / 2 : 16, bytes = box0 * BOX1 * BOX2 * 2;
                unsigned long long dim[3] = {D0, D1, D2}, str[2] = {P0 * 2, P0 * 2 * D1};
                unsigned box[3] = {box0, BOX1, BOX2}, es[3] = {1, 1, 1};
                CUtensorMap m[2];
                if (enc(&m[0], CU_TENSOR_MAP_DATA_TYPE_BFLOAT16, 3, dg, dim, str, box, es, CU_TENSOR_MAP_INTERLEAVE_NONE,
                        (CUtensorMapSwizzle)sw, CU_TENSOR_MAP_L2_PROMOTION_NONE, CU_TENSOR_MAP_FLOAT_OOB_FILL_NONE) ||
                    enc(&m[1], CU_TENSOR_MAP_DATA_TYPE_BFLOAT16, 3, ds, dim, str, box, es, CU_TENSOR_MAP_INTERLEAVE_NONE,
                        (CUtensorMapSwizzle)sw, CU_TENSOR_MAP_L2_PROMOTION_NONE, CU_TENSOR_MAP_FLOAT_OOB_FILL_NONE)) {
                    printf("encode failed (swizzle %d)\n", sw);
                    return 1;
                }
                cudaMemcpy(dtm, m, sizeof m, cudaMemcpyHostToDevice);
                cudaMemset(ds, 0, sizeof host);
                cudaMemset(dout, 0xee, 8192);
                /* the store's box: its corner at or above 0, its innermost coordinate a multiple of 16 bytes (past the tensor's
                   end is fine) - a store at a coordinate below 0, or at an innermost one not 16-byte aligned, faults on the
                   B300 ("an illegal instruction", nvcc's code as well as ours) */
                st[0] = cs[t][0] < 0 ? 0 : cs[t][0] & ~7;
                st[1] = cs[t][1] < 0 ? 0 : cs[t][1];
                st[2] = cs[t][2] < 0 ? 0 : cs[t][2];
                k_tmap<<<1, 64, 8192>>>(dtm, dtm + 1, dout, cs[t][0], cs[t][1], cs[t][2], (int)bytes, late, st[0], st[1], st[2]);
                if (cudaDeviceSynchronize()) {
                    printf("launch: %s\n", cudaGetErrorString(cudaGetLastError()));
                    return 1;
                }
                cudaMemcpy(got, dout, bytes, cudaMemcpyDeviceToHost);
                cudaMemcpy(back, ds, sizeof back, cudaMemcpyDeviceToHost);
                memset(want_back, 0, sizeof want_back);
                for (k = 0; k < BOX2; k++)
                    for (j = 0; j < BOX1; j++)
                        for (i = 0; i < (int)box0; i++) {
                            int x = cs[t][0] + i, y = cs[t][1] + j, z = cs[t][2] + k, in = x >= 0 && x < D0 && y >= 0 && y < D1 && z >= 0 && z < D2;
                            int sx = st[0] + i, sy = st[1] + j, sz = st[2] + k, sin = sx < D0 && sy < D1 && sz < D2;
                            unsigned a = ((k * BOX1 + j) * box0 + i) * 2;
                            uint16_t v = in ? host[(z * D1 + y) * P0 + x] : 0;
                            if (sw)
                                a ^= (a >> 7 & ((16u << sw) / 16 - 1)) << 4;
                            memcpy(want + a, &v, 2);
                            if (sin)
                                want_back[(sz * D1 + sy) * P0 + sx] = v;
                        }
                if (memcmp(got, want, bytes)) {
                    for (i = 0; i < (int)bytes && got[i] == want[i]; i++)
                        ;
                    printf("load: swizzle %d box at (%d,%d,%d)%s: byte %d is %02x, not %02x\n", sw, cs[t][0], cs[t][1], cs[t][2],
                           late ? " (bytes expected late)" : "", i, got[i], want[i]);
                    bad++;
                }
                if (memcmp(back, want_back, sizeof back)) {
                    for (i = 0; back[i] == want_back[i]; i++)
                        ;
                    printf("store: swizzle %d box at (%d,%d,%d): element %d is %04x, not %04x\n", sw, st[0], st[1], st[2], i,
                           back[i], want_back[i]);
                    bad++;
                }
            }
    cudaMalloc((void **)&dbi, 4096);
    cudaMalloc((void **)&dbo, 4096);
    for (i = 0; i < 4096; i++)
        want[i] = (unsigned char)(i * 13 + 5);
    cudaMemcpy(dbi, want, 4096, cudaMemcpyHostToDevice);
    cudaMemset(dbo, 0, 4096);
    k_bulk<<<1, 32, 4096>>>(dbi, dbo, 4096);
    cudaDeviceSynchronize();
    cudaMemcpy(got, dbo, 4096, cudaMemcpyDeviceToHost);
    if (memcmp(got, want, 4096))
        printf("bulk copy differs\n"), bad++;
    printf(bad ? "FAIL: %d\n" : "ok\n", bad);
    return bad != 0;
}

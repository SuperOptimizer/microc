/* nvcc: -arch=sm_120 */
/* The constant of an index into shared memory goes into the load (ptx.c's sh_index): sR + (x + 320) * 2 + y of an
   unrolled loop's copies is one address and [r+640], [r+656], ... The index is made wider with its constant inside
   (the sum was made by multiplying out and carries no promise that it does not wrap), which only a reader of the low
   half may ignore: so also the cases where it may not be done or must still come out right: an unsigned index whose
   sum wraps (5 + 0xffffffff is 4: zero-extended it is 4, while 5 + the constant widened is not), the same address
   read whole (compared, stored, made a number), an address chosen in a loop (a phi), a negative constant, a constant
   under a product, a store through such an address, and an index that is negative before its constant is added (the
   32-bit register is then below the array and the load's constant brings it back: on the CPU's run time an address
   just above 2^32, ptxexec.c's SEA). Every result is checked against the host. */
#include <cuda_runtime.h>
#include <stdio.h>

enum { HK = 32, HS = HK + 8, TS = 64, NO = 12 };

__global__ void __launch_bounds__(256) kx(const unsigned short *in, unsigned long long *o, unsigned un, int neg)
{
    __shared__ __align__(16) unsigned short sR[TS * HS];
    __shared__ unsigned long long keep[256];
    const int tx = threadIdx.x, warp = tx >> 5, lane = tx & 31, g = lane >> 2, t = lane & 3;
    const int wj = warp % 2 * 16;
    for (int e = tx; e < TS * HS; e += 256) sR[e] = in[e];
    __syncthreads();
    unsigned long long *r = o + (size_t)tx * NO;
    /* the shape of the product kernel: rows 8 apart, two loads each */
    unsigned s = 0;
#pragma unroll
    for (int kk = 0; kk < HK; kk += 16) {
#pragma unroll
        for (int b = 0; b < 4; b++) {
            const unsigned short *q = sR + (wj + b * 8 + g) * HS + kk + 2 * t;
            s += (*(const unsigned *)q ^ *(const unsigned *)(q + 8)) * (unsigned)(b + 3 * kk + 1);
        }
    }
    r[0] = s;
    /* an unsigned index whose sum wraps: un is 0xfffffff0, and ui + 40 is tx + 24 */
    const unsigned ui = un + (unsigned)tx;
    r[1] = sR[ui + 40u] + 65536u * sR[ui + 100u];
    /* a negative constant, and a constant under a product */
    r[2] = sR[(tx + 3) * 7 - 20] + 65536u * sR[(tx + neg) * 5 - 3];
    /* the address read whole: as a number, compared, and kept in memory */
    const unsigned short *w = sR + (tx + 9) * 3;
    keep[tx] = (unsigned long long)(size_t)(w - sR) + (w > sR + 100 ? 1000000u : 0u);
    r[3] = keep[tx] + *w;
    r[4] = (unsigned long long)(size_t)((sR + (tx * 2 + 17)) - (sR + (tx + 1))) + 4096u * (unsigned long long)(size_t)(&sR[ui + 50u] - sR);
    /* an address a loop carries */
    const unsigned short *pp = sR + (tx + 2) * 4;
    unsigned a = 0;
    for (int i = 0; i < (tx & 7) + 1; i++) {
        a += pp[i + 3] * (unsigned)(i + 1);
        pp += (i + 5) * 2;
    }
    r[5] = a;
    /* 2-D, the row a constant further on, a long index beside it */
    unsigned short (*m)[HS] = (unsigned short (*)[HS])sR;
    const long lj = (long)(tx & 15) + 1;
    r[6] = m[g + 2][t + 5] + 65536u * m[g + 4][lj + 2];
    r[7] = (&m[g + 1][lj])[t * 3 + 2];
    __syncthreads();
    /* stores through such addresses, read back by the same thread */
    unsigned short *st = sR + (tx * 9 + 1);
    st[4] = (unsigned short)(tx * 5 + 1);
    sR[(tx * 9 + 3) + 4] = (unsigned short)(tx * 11 + 2);
    r[8] = st[4] + 65536u * st[6];
    __syncthreads();
    /* a byte view and a word view of the same place */
    const unsigned char *bq = (const unsigned char *)sR + (tx + 600) * 4 + 2;
    r[9] = bq[0] + 256u * bq[1] + 65536u * (unsigned)*(const unsigned short *)(bq + 2);
    r[10] = sR[(tx ^ 5) + 2048 - 100] + 65536u * sR[(tx - neg) * 5 + 30];   /* (tx - 1) * 5 is - 5 for thread 0: the register is below the array */
    r[11] = *(const unsigned *)(sR + ((tx & 31) + 4) * HS + 2 * (tx >> 5) + 6);
}

int main()
{
    static unsigned short hb[TS * HS];
    static unsigned long long ho[256 * NO], w[NO];
    unsigned short *g;
    unsigned long long *d;
    for (int i = 0; i < TS * HS; i++)
        hb[i] = (unsigned short)(i * 40503u + 977u);
    cudaMalloc(&g, sizeof hb);
    cudaMalloc(&d, sizeof ho);
    cudaMemcpy(g, hb, sizeof hb, cudaMemcpyHostToDevice);
    kx<<<1, 256>>>(g, d, 0xfffffff0u, 1);
    cudaMemcpy(ho, d, sizeof ho, cudaMemcpyDeviceToHost);
    int bad = 0;
#define U32AT(i) ((unsigned)hb[i] | (unsigned)hb[(i) + 1] << 16)
    for (int tx = 0; tx < 256; tx++) {
        const int warp = tx >> 5, lane = tx & 31, gg = lane >> 2, t = lane & 3, wj = warp % 2 * 16;
        unsigned s = 0;
        for (int kk = 0; kk < HK; kk += 16)
            for (int b = 0; b < 4; b++) {
                const int q = (wj + b * 8 + gg) * HS + kk + 2 * t;
                s += (U32AT(q) ^ U32AT(q + 8)) * (unsigned)(b + 3 * kk + 1);
            }
        w[0] = s;
        const unsigned ui = 0xfffffff0u + (unsigned)tx;
        w[1] = hb[ui + 40u] + 65536u * hb[ui + 100u];
        w[2] = hb[(tx + 3) * 7 - 20] + 65536u * hb[(tx + 1) * 5 - 3];
        w[3] = (unsigned long long)((tx + 9) * 3) + ((tx + 9) * 3 > 100 ? 1000000u : 0u) + hb[(tx + 9) * 3];
        w[4] = (unsigned long long)(tx + 16) + 4096u * (unsigned long long)(ui + 50u);
        {
            int p = (tx + 2) * 4;
            unsigned a = 0;
            for (int i = 0; i < (tx & 7) + 1; i++) {
                a += hb[p + i + 3] * (unsigned)(i + 1);
                p += (i + 5) * 2;
            }
            w[5] = a;
        }
        const long lj = (long)(tx & 15) + 1;
        w[6] = hb[(gg + 2) * HS + t + 5] + 65536u * hb[(gg + 4) * HS + lj + 2];
        w[7] = hb[(gg + 1) * HS + lj + t * 3 + 2];
        /* the stores: thread tx writes sR[9 tx + 5] and sR[9 tx + 7], and reads both */
        w[8] = (unsigned short)(tx * 5 + 1) + 65536u * (unsigned short)(tx * 11 + 2);
        {
            /* (after every thread's stores: sc is the array with them applied) */
            static unsigned short sc[TS * HS];
            if (!tx) {
                for (int i = 0; i < TS * HS; i++) sc[i] = hb[i];
                for (int u = 0; u < 256; u++) { sc[u * 9 + 5] = (unsigned short)(u * 5 + 1); sc[u * 9 + 7] = (unsigned short)(u * 11 + 2); }
            }
            const unsigned char *bq = (const unsigned char *)sc + (tx + 600) * 4 + 2;
            w[9] = bq[0] + 256u * bq[1] + 65536u * (unsigned)sc[(tx + 600) * 2 + 2];
            w[10] = sc[(tx ^ 5) + 1948] + 65536u * sc[(tx - 1) * 5 + 30];
            const int q = ((tx & 31) + 4) * HS + 2 * (tx >> 5) + 6;
            w[11] = (unsigned)sc[q] | (unsigned)sc[q + 1] << 16;
        }
        for (int k = 0; k < NO; k++)
            if (ho[tx * NO + k] != w[k] && bad++ < 8)
                printf("t %d k %d: %llx, host %llx\n", tx, k, ho[tx * NO + k], w[k]);
    }
    printf("%llx %llx %llx %llx %llx %llx\n", ho[77 * NO], ho[77 * NO + 1], ho[77 * NO + 2], ho[77 * NO + 5], ho[77 * NO + 6], ho[77 * NO + 11]);
    printf("shidx: %s\n", bad ? "FAIL" : "ok");
    return 0;
}

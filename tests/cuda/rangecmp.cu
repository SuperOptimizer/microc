/* nvcc: -arch=sm_120 */
/* ptx.c range_fold: comparisons that the ranges decide are their results, and the ranges know 64-bit values (a tile
   counted in int64_t and taken apart with / and %), the remainders by a constant as div_const writes them (0 .. c - 1),
   x - (x & -2^k), multiples of 2^k (2 x % 10 is 8 at most), a counter whose way back is "e + K < N", and threadIdx below
   launch_bounds. nwc's staging loops test coordinates that these keep inside the tensor. Here: tests that are always
   true and must go, and their neighbours that hold for some values only and must stay (a bound one higher, the last
   thread of a block one larger than the step), each kernel's output against the host. */
#include <cuda_runtime.h>
#include <stdio.h>
#include <stdint.h>

enum { T = 16 * 16 * 2, NB = 7 };

/* a tile per round: x0 0..56 by 8, y0 0..56 by 8, z0 0..60 by 4; e from threadIdx below 1024 */
__device__ unsigned body(int64_t tile, int e, const unsigned *in)
{
    int64_t bt = tile;
    const int x0 = (int)(bt % 8) * 8; bt /= 8;
    const int y0 = (int)(bt % 8) * 8; bt /= 8;
    const int z0 = (int)(bt % 16) * 4; bt /= 16;
    const int pp = e / 8 % 128, v = pp * 2;
    const int oz = z0 + v / 64, oy = y0 + v / 8 % 8, ox = x0 + v % 8;
    const int64_t co = (int64_t)(e / 1024 * 8 + e % 8);
    unsigned r = 0;
    if (co < 32 && oz < 64 && oy < 64 && ox < 64) r += in[(oz * 64 + oy) % 4096] ^ (unsigned)ox;  /* always */
    if (ox + 1 < 64) r += 3u;                                                                      /* always (ox even) */
    if (ox + 2 < 64) r += 5u;                                                                      /* not for ox = 62 */
    if (oz < 63) r += 7u;                                                                          /* not for oz = 63 */
    const int q = (e % 300) * 2, px = q % 10, py = q / 10 % 10, pz = q / 100;
    if (px + 1 < 10 && py < 10 && pz < 6) r += 11u;                                                /* always */
    if (px < 8) r += 13u;                                                                          /* not for px = 8 */
    if (bt == 0 && tile >= 0) r += 17u;                                                            /* bt: tile < 1024 */
    return r;
}

__global__ void __launch_bounds__(288) ka(const unsigned *in, unsigned *o)
{
    const int64_t tb = (int64_t)blockIdx.x * 150, te = tb + 150 < 1024 ? tb + 150 : 1024;
    unsigned acc = 0;
    for (int64_t tile = tb; tile < te; tile++)
        for (int e = threadIdx.x; e < 4096; e += 288)
            acc = acc * 3u + body(tile, e, in);
    o[blockIdx.x * 288 + threadIdx.x] = acc;
}

/* no launch_bounds: threadIdx up to 1023, and e % 8 + 1 of a block larger than the step */
__global__ void kb(const unsigned *in, unsigned *o)
{
    unsigned acc = 0;
    const int t = threadIdx.x;
    for (int e = t; e < 600; e += 64) {
        const int c = e / 64 + t / 64;   /* up to 9 + 15 */
        acc = acc * 5u + (c < 10 ? in[e] : 1u) + (e % 64 < 64 ? 2u : 0u);
    }
    o[t] = acc;
}

static unsigned hbody(int64_t tile, int e, const unsigned *in)
{
    int64_t bt = tile;
    const int x0 = (int)(bt % 8) * 8; bt /= 8;
    const int y0 = (int)(bt % 8) * 8; bt /= 8;
    const int z0 = (int)(bt % 16) * 4; bt /= 16;
    const int pp = e / 8 % 128, v = pp * 2;
    const int oz = z0 + v / 64, oy = y0 + v / 8 % 8, ox = x0 + v % 8;
    const int64_t co = (int64_t)(e / 1024 * 8 + e % 8);
    unsigned r = 0;
    if (co < 32 && oz < 64 && oy < 64 && ox < 64) r += in[(oz * 64 + oy) % 4096] ^ (unsigned)ox;
    if (ox + 1 < 64) r += 3u;
    if (ox + 2 < 64) r += 5u;
    if (oz < 63) r += 7u;
    const int q = (e % 300) * 2, px = q % 10, py = q / 10 % 10, pz = q / 100;
    if (px + 1 < 10 && py < 10 && pz < 6) r += 11u;
    if (px < 8) r += 13u;
    if (bt == 0 && tile >= 0) r += 17u;
    return r;
}

int main()
{
    static unsigned hi[4096], ho[NB * 288], hb[1024], *di, *dx, *db;
    for (int i = 0; i < 4096; i++) hi[i] = (unsigned)i * 2654435761u + 12345u;
    cudaMalloc(&di, sizeof hi); cudaMalloc(&dx, sizeof ho); cudaMalloc(&db, sizeof hb);
    cudaMemcpy(di, hi, sizeof hi, cudaMemcpyHostToDevice);
    ka<<<NB, 288>>>(di, dx);
    kb<<<1, 1024>>>(di, db);
    cudaMemcpy(ho, dx, sizeof ho, cudaMemcpyDeviceToHost);
    cudaMemcpy(hb, db, sizeof hb, cudaMemcpyDeviceToHost);
    int bad = 0;
    for (int b = 0; b < NB; b++)
        for (int t = 0; t < 288; t++) {
            const int64_t tb = (int64_t)b * 150, te = tb + 150 < 1024 ? tb + 150 : 1024;
            unsigned acc = 0;
            for (int64_t tile = tb; tile < te; tile++)
                for (int e = t; e < 4096; e += 288)
                    acc = acc * 3u + hbody(tile, e, hi);
            if (ho[b * 288 + t] != acc && bad++ < 6)
                printf("ka %d %d: %08x, host %08x\n", b, t, ho[b * 288 + t], acc);
        }
    for (int t = 0; t < 1024; t++) {
        unsigned acc = 0;
        for (int e = t; e < 600; e += 64) {
            const int c = e / 64 + t / 64;
            acc = acc * 5u + (c < 10 ? hi[e] : 1u) + (e % 64 < 64 ? 2u : 0u);
        }
        if (hb[t] != acc && bad++ < 6)
            printf("kb %d: %08x, host %08x\n", t, hb[t], acc);
    }
    printf("%08x %08x %08x %08x\n", ho[0], ho[3 * 288 + 100], ho[6 * 288 + 287], hb[500]);
    printf("rangecmp: %s\n", bad ? "FAIL" : "ok");
    return 0;
}

/* Counted loops of device code that are not unrolled whole: a loop of 8 copies after the copies that make the rest a
   multiple of 8 (parse.c, UNROLL_PART), with a break, a continue and a switch inside, a count that is no multiple of 8,
   and a value the loop carries round that is read after it as well (ptx.c's coalesce once gave such a value its phi's
   register although it was made again where it was read: the way back brought nothing, #pragma unroll 8 of 64 rounds
   ran the first 8 eight times). Each kernel's sums are held against the same loops run by the host. */
#include <stdio.h>
#include <cuda_runtime.h>

#define NT 64

#define HASH(h, k) ((h) ^= (h) >> 16, (h) *= 0x85ebca6bu, (h) = ((h) << 7 | (h) >> 25) + (unsigned)(k))

#define BODY_ROUNDS(R) \
    unsigned h = u; int k; \
    for (k = 0; k < R; k++) { HASH(h, k); } \
    return h;

#define BODY_BREAK \
    unsigned h = u; int k; \
    for (k = 0; k < 100; k++) { HASH(h, k); if ((h & 31) == 7) break; } \
    return h + (unsigned)k * 1000003u;

#define BODY_CONT \
    unsigned h = u, s = 0; int k; \
    for (k = 3; k < 90; k += 2) { HASH(h, k); if (h & 4) continue; s += h >> 3; if (s > 0xf0000000u) break; } \
    return h ^ s ^ (unsigned)k;

#define BODY_SWITCH \
    unsigned h = u, s = 1; int k; \
    for (k = 0; k < 37; k++) { \
        HASH(h, k); \
        switch (h & 7) { \
        case 0: s += h; break; \
        case 1: s ^= h >> 5; break; \
        case 2: s = s * 3 + 1; break; \
        case 5: continue; \
        default: s -= (unsigned)k; break; \
        } \
        s = s << 1 | s >> 31; \
    } \
    return h + s;

/* a value carried round and read after the loop, and one made from a counter that the loop's own phi moves change */
#define BODY_CARRY \
    unsigned h = u, t = 5, acc = 0; int k; \
    for (k = 0; k < 64; k++) { acc += t; t = h + 5; h = (h >> 3) + (unsigned)k * 2654435761u; if (acc == 12345u) break; } \
    return acc * 31 + t + h;

__device__ static unsigned d_rounds64(unsigned u) { BODY_ROUNDS(64) }
__device__ static unsigned d_rounds43(unsigned u) { BODY_ROUNDS(43) }
__device__ static unsigned d_break(unsigned u) { BODY_BREAK }
__device__ static unsigned d_cont(unsigned u) { BODY_CONT }
__device__ static unsigned d_switch(unsigned u) { BODY_SWITCH }
__device__ static unsigned d_carry(unsigned u) { BODY_CARRY }
__device__ static unsigned d_prag(unsigned u)
{
    unsigned h = u;
    int k;
#pragma unroll 8
    for (k = 0; k < 64; k++) {
        HASH(h, k);
    }
    return h;
}
static unsigned h_rounds64(unsigned u) { BODY_ROUNDS(64) }
static unsigned h_rounds43(unsigned u) { BODY_ROUNDS(43) }
static unsigned h_break(unsigned u) { BODY_BREAK }
static unsigned h_cont(unsigned u) { BODY_CONT }
static unsigned h_switch(unsigned u) { BODY_SWITCH }
static unsigned h_carry(unsigned u) { BODY_CARRY }

__global__ void kern(const unsigned *u, unsigned *o)
{
    int i = threadIdx.x;
    o[i * 7 + 0] = d_rounds64(u[i]);
    o[i * 7 + 1] = d_rounds43(u[i]);
    o[i * 7 + 2] = d_break(u[i]);
    o[i * 7 + 3] = d_cont(u[i]);
    o[i * 7 + 4] = d_switch(u[i]);
    o[i * 7 + 5] = d_carry(u[i]);
    o[i * 7 + 6] = d_prag(u[i]);
}

int main(void)
{
    static const char *const name[7] = {"rounds64", "rounds43", "break", "continue", "switch", "carry", "pragma"};
    unsigned hu[NT], ho[NT * 7], *u, *o, seed = 99, bad[7] = {0, 0, 0, 0, 0, 0, 0};
    int i, j;
    for (i = 0; i < NT; i++) {
        seed = seed * 1664525u + 1013904223u;
        hu[i] = seed;
    }
    cudaMalloc(&u, sizeof hu);
    cudaMalloc(&o, sizeof ho);
    cudaMemcpy(u, hu, sizeof hu, cudaMemcpyHostToDevice);
    kern<<<1, NT>>>(u, o);
    cudaMemcpy(ho, o, sizeof ho, cudaMemcpyDeviceToHost);
    for (i = 0; i < NT; i++) {
        unsigned want[7];
        want[0] = h_rounds64(hu[i]); want[1] = h_rounds43(hu[i]); want[2] = h_break(hu[i]); want[3] = h_cont(hu[i]);
        want[4] = h_switch(hu[i]); want[5] = h_carry(hu[i]); want[6] = h_rounds64(hu[i]);
        for (j = 0; j < 7; j++)
            bad[j] += ho[i * 7 + j] != want[j];
    }
    for (j = 0; j < 7; j++)
        printf("%s %s\n", name[j], bad[j] ? "WRONG" : "ok");
    return 0;
}

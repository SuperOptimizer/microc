/* Registers in place (2026-11-28; src/ptx.c ip_run, MCC_NOINPLACE and MCC_NOBITFWD): a float's bits read in a
   block after the one that made it, values changed on one side of an "if" and read after it, copies both of
   whose registers are wanted at once (which must stay two), a swap in a loop, and the same under guards that
   differ by thread. The device's results against the host's. */
#include <stdio.h>
#include <string.h>
#include <cuda_runtime.h>

#define NV 2048

__host__ __device__ static unsigned fbits(float f)
{
#ifdef __CUDA_ARCH__
    return __float_as_uint(f);
#else
    unsigned u;
    memcpy(&u, &f, 4);
    return u;
#endif
}

__host__ __device__ static unsigned one(unsigned t, float s, unsigned seed)
{
    float q[8];
    unsigned mn = 0xffffffffu, h = seed, a, b, c;
    for (int i = 0; i < 8; i++) {
        q[i] = (float)((int)((t * 2654435761u + (unsigned)i * 40503u) >> 20) - 2048) * s;
        mn = min(mn, (fbits(q[i]) & 0x7fffffffu) - 1u);
    }
    /* each value's bits again in a block of its own, changed there or not */
    for (int i = 0; i < 8; i++) {
        unsigned u = fbits(q[i]), m = u & 0x7fffffffu;
        if (m > mn + (unsigned)i * 4096u && (h & 1u)) {
            q[i] = q[i] * 0.5f;
            h = h * 31u + m;
        } else if (m == 0u)
            h ^= 0x55u;
        h = (h ^ fbits(q[i])) * 16777619u + (u >> 31);
    }
    /* copies whose two registers are both wanted, and a swap */
    a = h; b = h ^ t; c = a;
    for (unsigned k = 0; k < (t & 7u); k++) {
        unsigned x = a;
        a = b + k;
        b = x ^ c;
        if (a & 4u) c = b; else c += a;
    }
    h = a * 3u + b * 5u + c * 7u;
    if (t & 16u) { unsigned x = a; a = b; b = x; }
    return h ^ (a - b);
}

__global__ void k_inplace(float s, unsigned seed, unsigned *o)
{
    unsigned t = blockIdx.x * blockDim.x + threadIdx.x;
    o[t] = one(t, s, seed);
}

int main(void)
{
    static unsigned ho[NV];
    unsigned *o;
    int bad = 0;
    cudaMalloc(&o, sizeof ho);
    for (int pass = 0; pass < 3; pass++) {
        const float s = pass == 0 ? 0.37f : pass == 1 ? 0.f : -1e-3f;
        const unsigned seed = pass == 0 ? 1u : pass == 1 ? 0x80000001u : 12345u;
        k_inplace<<<NV / 128, 128>>>(s, seed, o);
        cudaMemcpy(ho, o, sizeof ho, cudaMemcpyDeviceToHost);
        for (unsigned t = 0; t < NV; t++)
            if (ho[t] != one(t, s, seed)) bad++;
    }
    printf("registers in place %s\n", bad ? "WRONG" : "ok");
    return 0;
}

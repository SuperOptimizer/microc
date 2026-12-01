/* A loop that counts to a constant and whose body is calls of always_inline functions (themselves made of such loops
   and calls, three deep): the unroller of -O3 measures the body with what those calls bring (opt_inline.c
   inline_grows), so 16 trips of four kernels stay a loop instead of becoming 64 kernels in line (the shape of
   volcomp.h's vf_dct16_inv_avx2, 19758 instructions unrolled where the loop is 1391). Output only: a short body of
   small always_inline calls is still unrolled, a long one is not, and both compute the same. The expected output is
   what gcc -O1 prints for this file. */
#include <stdio.h>

#define AI __attribute__((always_inline)) static inline

AI void rot(float *v) { const float t = v[0]; v[0] = v[1]; v[1] = v[2]; v[2] = v[3]; v[3] = t; }
AI void bfly(float *in, float *out)
{
    for (int k = 0; k < 8; k++) out[k] = in[k] + in[15 - k], out[15 - k] = in[k] - in[15 - k];
    for (int k = 0; k < 4; k++) rot(out + 4 * k);
}
AI void line(float *p, int es, int inverse)
{
    float in[16], out[16];
    for (int t = 0; t < 16; t++) in[t] = p[t * es];
    if (inverse) { bfly(in, out); bfly(out, in); for (int t = 0; t < 16; t++) out[t] = in[t] * 0.5f; }
    else bfly(in, out);
    for (int t = 0; t < 16; t++) p[t * es] = out[t];
}
AI int small(int x, int k) { return x * 3 + k; }

__attribute__((noinline)) static void planes(float *blk, unsigned zmask, unsigned hmask)
{
    for (int z = 0; z < 16; z++) {
        if (!(zmask >> z & 1u)) continue;
        float *pl = blk + z * 256;
        line(pl, 1, 1);
        if (hmask >> z & 1u) line(pl + 128, 1, 1);
        line(pl, 16, 1);
        line(pl + 8, 16, 0);
    }
    for (int y = 0; y < 16; y++) {
        line(blk + y * 16, 256, 0);
        line(blk + y * 16 + 8, 256, 1);
    }
}

__attribute__((noinline)) static int corners(const int *c)
{
    int s = 0;
    for (int k = 0; k < 8; k++) s = small(s, c[k]) ^ small(c[k], k);
    return s;
}

int main(void)
{
    static float blk[4096];
    static const int c[8] = {3, -1, 4, 1, -5, 9, 2, -6};
    double sum = 0, alt = 0;
    for (int i = 0; i < 4096; i++) blk[i] = (float)(i * 7 % 13 - 6);
    planes(blk, 0xb7e5u, 0x0f0fu);
    for (int i = 0; i < 4096; i++) sum += blk[i], alt += (i & 1 ? -1 : 1) * blk[i] * (i % 7);
    printf("planes %g %g %g %g %g\n", sum, alt, blk[0], blk[1234], blk[4095]);
    printf("corners %d\n", corners(c));
    return 0;
}

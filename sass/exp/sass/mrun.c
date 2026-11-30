/* mrun CUBIN: the fp4 product kernel k_f4 against the same in C */
#include <cuda.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#define CK(x) do { CUresult r_ = (x); if (r_) { const char *s_; cuGetErrorString(r_, &s_); printf("%s: %s\n", #x, s_); return 1; } } while (0)
static float e2m1(unsigned n) { static const float m[8] = {0, .5f, 1, 1.5f, 2, 3, 4, 6}; return n & 8 ? -m[n & 7] : m[n & 7]; }
int main(int argc, char **argv)
{
    CUdevice dev; CUcontext ctx; CUmodule mod; CUfunction f; CUdeviceptr da, db, dsa, dsb, dc;
    static unsigned a[32][4], b[32][2], sa[32], sb[32]; static float c[32][4], A[16][64], B[64][8], SA[16][2], SB[8][2];
    static char img[1 << 22]; FILE *fp = fopen(argv[1], "rb"); int l, i, j, n, r, k, bad = 0, seed = argc > 2 ? atoi(argv[2]) : 1;
    double worst = 0;
    if (!fp || !fread(img, 1, sizeof img, fp)) return 2;
    srand(seed);
    for (l = 0; l < 32; l++) {
        for (i = 0; i < 4; i++) a[l][i] = (unsigned)rand() ^ (unsigned)rand() << 16;
        for (i = 0; i < 2; i++) b[l][i] = (unsigned)rand() ^ (unsigned)rand() << 16;
        sa[l] = (unsigned)(120 + rand() % 14) | (unsigned)(120 + rand() % 14) << 8;
        sb[l] = (unsigned)(120 + rand() % 14) | (unsigned)(120 + rand() % 14) << 8;
    }
    for (l = 0; l < 32; l++) {
        int g = l >> 2, t = l & 3;
        for (j = 0; j < 2; j++) for (n = 0; n < 8; n++) {
            A[g][32 * j + 8 * t + n] = e2m1(a[l][2 * j] >> 4 * n & 15);
            A[g + 8][32 * j + 8 * t + n] = e2m1(a[l][2 * j + 1] >> 4 * n & 15);
            B[32 * j + 8 * t + n][g] = e2m1(b[l][j] >> 4 * n & 15);
        }
    }
    for (r = 0; r < 8; r++) for (j = 0; j < 2; j++) {
        SA[r][j] = (float)ldexp(1.0, (int)(sa[4 * r] >> 8 * j & 255) - 127);
        SA[r + 8][j] = (float)ldexp(1.0, (int)(sa[4 * r + 1] >> 8 * j & 255) - 127);
        SB[r][j] = (float)ldexp(1.0, (int)(sb[4 * r] >> 8 * j & 255) - 127);
    }
    CK(cuInit(0)); CK(cuDeviceGet(&dev, 0)); CK(cuCtxCreate(&ctx, 0, 0, dev));
    CK(cuModuleLoadData(&mod, img)); CK(cuModuleGetFunction(&f, mod, "k_f4"));
    CK(cuMemAlloc(&da, sizeof a)); CK(cuMemAlloc(&db, sizeof b)); CK(cuMemAlloc(&dsa, sizeof sa)); CK(cuMemAlloc(&dsb, sizeof sb)); CK(cuMemAlloc(&dc, sizeof c));
    CK(cuMemcpyHtoD(da, a, sizeof a)); CK(cuMemcpyHtoD(db, b, sizeof b)); CK(cuMemcpyHtoD(dsa, sa, sizeof sa)); CK(cuMemcpyHtoD(dsb, sb, sizeof sb));
    { void *p[] = {&da, &db, &dsa, &dsb, &dc}; CK(cuLaunchKernel(f, 1, 1, 1, 32, 1, 1, 0, 0, p, 0)); }
    CK(cuCtxSynchronize()); CK(cuMemcpyDtoH(c, dc, sizeof c));
    for (l = 0; l < 32; l++) for (i = 0; i < 4; i++) {
        int row = (l >> 2) + 8 * (i >> 1), col = 2 * (l & 3) + (i & 1); double s = 0, d;
        for (k = 0; k < 64; k++) s += (double)A[row][k] * B[k][col] * SA[row][k >> 5] * SB[col][k >> 5];
        d = fabs(s - c[l][i]);
        if (d > worst) worst = d;
        if (d > 1e-4 * (fabs(s) + 1)) { if (bad++ < 4) printf("row %d col %d: %g, C has %g\n", row, col, (double)c[l][i], s); }
    }
    printf("%s: %d of 128 differ, largest difference %g, C[0][0] = %g\n", argv[1], bad, worst, (double)c[0][0]);
    return bad != 0;
}

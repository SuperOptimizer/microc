/* iv_reduce: two sums of one loop taken apart, the second made of the first ("s[t->i0 + k - sl]": the index, then
   the address that reads it). The second one's fixed part was worked out in front of the loop from the first as it
   stands inside the loop: the index of the trip before (ultra src/volpkg.c; wrong sum at -O2, a wild read in ultra). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define MAXT 8
typedef struct { int64_t i0; int n; float w[MAXT]; } tap;
__attribute__((noinline)) static void taps_of(int64_t j, int num, int den, tap *t)
{
    const int64_t a = j * num, b = (j + 1) * num;
    t->i0 = a / den, t->n = 0;
    for (int64_t i = t->i0; i * den < b; i++) {
        const int64_t lo = i * den > a ? i * den : a, hi = (i + 1) * den < b ? (i + 1) * den : b;
        t->w[t->n++] = (float)(hi - lo) / (float)den;
    }
}
__attribute__((noinline)) static float pass_x(const uint8_t *src, const int64_t sl[3], const int64_t sn[3], const int64_t n[3], const tap *tx, int zreal)
{
    float tot = 0;
    for (int64_t z = 0; z < sn[0]; z++)
        for (int64_t y = 0; y < sn[1]; y++) {
            const uint8_t *s = src + ((size_t)z * sn[1] + y) * sn[2];
            for (int64_t x = 0; x < n[2]; x++) {
                const tap *t = &tx[x];
                float sv = 0, sw = 0;
                for (int k = 0; k < t->n; k++) {
                    const int64_t i = t->i0 + k - sl[2];
                    const uint8_t v = i >= 0 && i < sn[2] ? s[i] : 0;
                    sv += t->w[k] * v, sw += v || (zreal && i >= 0 && i < sn[2]) ? t->w[k] : 0;
                }
                tot += sv + sw;
            }
        }
    return tot;
}
int main(void)
{
    enum { S = 48, O = 18 };
    const int64_t sl[3] = {0, 0, 0}, sn[3] = {S, S, S}, n[3] = {O, O, O};
    uint8_t *src = malloc(S * S * S);
    for (int i = 0; i < S * S * S; i++) src[i] = (uint8_t)(i % 7);
    tap *tx = malloc(sizeof(tap) * O);
    for (int j = 0; j < O; j++) taps_of(j, 8, 3, &tx[j]);
    printf("%.1f\n", pass_x(src, sl, sn, n, tx, 0));
    return 0;
}
